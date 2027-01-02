package config

// loader.go — 统一配置加载：.env → config.yml → ${KEY} 展开 → 端口表 → 校验。
// 语义与 C++ 侧 common/misc/config_loader.* 保持一致；取值优先级：进程环境变量 > .env。
// 端口按连续 APP_TYPE 分块：port = port_bases[kind] + app_type * port_stride + (instance_id - 1)。

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"gbserver/go_services/internal/common/appconst"
	"gopkg.in/yaml.v3"
)

const (
	maxExpandDepth = 8
	maxAppType     = 64  // APP_TYPE 连续编号上限（1..64）
	portStride     = 100 // 每个服务类型预留 100 个端口
	maxInstanceID  = 100 // 实例号 1..100
)

// kcp 是 scene 的客户端直连端点（可靠 UDP），与 C++ config_loader 的 EndpointKind 一致。
// Go 服务不监听 KCP，但仍需认识这个类别，否则加载 config.yml 时会因未知 port_bases 直接拒绝。
var knownKinds = map[string]bool{"tcp": true, "kcp": true, "http": true, "admin": true, "go_http": true}

// Endpoint 是端口表展开后的一条监听端点。
type Endpoint struct {
	AppType    int
	Service    string
	Kind       string
	InstanceID int
	Port       int
}

func (e Endpoint) String() string {
	return fmt.Sprintf("%s[%d].%s (app_type=%d, port=%d)",
		e.Service, e.InstanceID, e.Kind, e.AppType, e.Port)
}

// Load 从默认位置加载配置并校验。
// config.yml 可通过 GB_CONFIG_FILE 指定，.env 可通过 GB_ENV_FILE 指定；
// 找不到 config.yml 时回退到纯环境变量模式（服务可独立运行）。
// appType 为 C++ APP_TYPE 枚举值，defaultName 用于纯 env 模式下的服务名兜底。
func Load(appType int, defaultName string) (Config, error) {
	yml := os.Getenv("GB_CONFIG_FILE")
	if yml == "" {
		yml = findDefaultYml()
	}
	if yml == "" {
		return loadFromEnvOnly(appType, defaultName)
	}
	envPath := os.Getenv("GB_ENV_FILE")
	if envPath == "" {
		envPath = filepath.Join(filepath.Dir(yml), ".env")
	}
	return LoadFrom(yml, envPath, appType, defaultName)
}

// LoadFrom 显式指定 config.yml 与 .env 路径加载（部署生成器与测试使用）。
func LoadFrom(ymlPath, envPath string, appType int, defaultName string) (Config, error) {
	envFile, err := loadDotEnv(envPath)
	if err != nil {
		return Config{}, fmt.Errorf(".env 解析失败: %w", err)
	}
	es := envSource{file: envFile}

	data, err := os.ReadFile(ymlPath)
	if err != nil {
		return Config{}, fmt.Errorf("加载配置失败: %s (%v)", ymlPath, err)
	}
	var root map[string]interface{}
	if err := yaml.Unmarshal(data, &root); err != nil {
		return Config{}, fmt.Errorf("加载配置失败: %s (%v)", ymlPath, err)
	}
	if root == nil {
		return Config{}, fmt.Errorf("配置文件缺少映射根节点: %s", ymlPath)
	}

	flat := make(map[string]string)
	flatten("", root, flat)
	for path, raw := range flat {
		v, err := expandValue(raw, path, es)
		if err != nil {
			return Config{}, err
		}
		flat[path] = v
	}
	endpoints, err := buildEndpoints(flat)
	if err != nil {
		return Config{}, err
	}

	// 集群标识必填：config.yml 的 cluster: "${GB_CLUSTER}" 展开后校验，缺 key 由 expandValue 报错
	cluster, ok := flat["cluster"]
	if !ok {
		return Config{}, fmt.Errorf("config.yml 缺少配置项: cluster（应引用 .env 中的 GB_CLUSTER）")
	}
	cluster = strings.TrimSpace(cluster)
	if err := ValidateClusterName(cluster); err != nil {
		return Config{}, fmt.Errorf("config.yml: %w", err)
	}

	cfg := Config{ConfigPath: ymlPath, EnvPath: envPath, AppType: appType, Cluster: cluster}
	cfg.ServiceID, err = instanceID(es)
	if err != nil {
		return Config{}, err
	}
	// Go 服务端口：与 C++ 侧共用同一张端口表，按 app_type 直接定位 go_http 块
	port := 0
	for _, e := range endpoints {
		if e.AppType == appType && e.Kind == "go_http" && e.InstanceID == cfg.ServiceID {
			port = e.Port
			break
		}
	}
	if port == 0 {
		return Config{}, fmt.Errorf("config.yml 未找到端点: app_type=%d, kind=go_http, instance_id=%d", appType, cfg.ServiceID)
	}
	cfg.HTTPAddr = ":" + strconv.Itoa(port)

	cfg.DBHTTPAddr = es.Get("GB_LOGIN_DB_HTTP_ADDR", deriveDBHTTPAddr(flat, endpoints, cfg.ServiceID))
	cfg.ServiceName = es.Get("SVC_NAME", firstNonEmpty(flat["service_types."+strconv.Itoa(appType)+".name"], defaultName))
	cfg.NatsURL = firstNonEmpty(flat["nats.url"], es.Get("SVC_NATS_URL", "nats://127.0.0.1:4222"))
	// 队列组默认用逻辑名 <服务名>-svc；natsclient 订阅时统一前置集群名（wire: <cluster>-<服务名>-svc）
	cfg.NatsQueueGroup = es.Get("SVC_NATS_QUEUE", cfg.ServiceName+"-svc")
	// 日志段与 C++ 共用 config.yml 的 log:，SVC_* 可覆盖；解析失败交给 Validate 报错。
	cfg.LogLevel = es.Get("SVC_LOG_LEVEL", firstNonEmpty(flat["log.level"], "info"))
	// GB_LOG_ROOT 覆盖 log.dir：quick_start 等编排脚本用它把各套实例的日志
	// 统一收拢到项目根 logs/，与 C++ 侧 gb::logcfg::LogRootOverride 语义一致。
	cfg.LogDir = resolveLogDir(
		firstNonEmpty(os.Getenv("GB_LOG_ROOT"), es.Get("SVC_LOG_DIR", flat["log.dir"])), ymlPath)
	cfg.LogConsole = boolFrom(es, "SVC_LOG_CONSOLE", flat["log.console"], true)
	cfg.LogAsync = boolFrom(es, "SVC_LOG_ASYNC", flat["log.async"], true)
	cfg.LogMaxSizeMB = intFrom(es, "SVC_LOG_MAX_SIZE_MB", flat["log.max_size_mb"], 100)
	cfg.LogMaxFiles = intFrom(es, "SVC_LOG_MAX_FILES", flat["log.max_files"], 10)
	cfg.AdminToken = firstNonEmpty(flat["admin.token"], es.Get("GB_ADMIN_TOKEN", ""))
	cfg.BindIP = firstNonEmpty(flat["bind_ip"], es.Get("GB_BIND_IP", "127.0.0.1"))
	cfg.AdvertiseIP = advertiseIP(flat, es, cfg.BindIP)
	// Go 服务（login/mail/chat）不参与分组：分组与权重只由 C++ game/gateway 的
	// -g/-w 声明，db 从 etcd 实时汇总；config.yml 不再有 groups 段。
	cfg.Group = -1
	cfg.EtcdURL = es.Get("GB_ETCD_URL", flat["etcd.url"])
	cfg.RequestTimeout = durationFrom(es, "SVC_REQUEST_TIMEOUT", 2*time.Second)
	cfg.ShutdownTimeout = durationFrom(es, "SVC_SHUTDOWN_TIMEOUT", 10*time.Second)
	cfg.LoginRateLimit = loginRateLimitFrom(es, flat)

	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}

// loadFromEnvOnly 是 config.yml 不存在时的回退路径（保留独立运行能力）。
func loadFromEnvOnly(appType int, defaultName string) (Config, error) {
	es := envSource{file: map[string]string{}}
	id, err := instanceID(es)
	if err != nil {
		return Config{}, err
	}
	name := es.Get("SVC_NAME", defaultName)
	cluster := strings.TrimSpace(es.Get("GB_CLUSTER", "default"))
	if err := ValidateClusterName(cluster); err != nil {
		return Config{}, err
	}
	cfg := Config{
		AppType:     appType,
		ServiceID:   id,
		ServiceName: name,
		Cluster:     cluster,
		HTTPAddr:    es.Get("SVC_HTTP_ADDR", ":8080"),
		DBHTTPAddr:  es.Get("GB_LOGIN_DB_HTTP_ADDR", "http://127.0.0.1:20100"),
		NatsURL:     es.Get("SVC_NATS_URL", "nats://127.0.0.1:4222"),
		// 队列组默认逻辑名 <服务名>-svc，由 natsclient 前置集群名
		NatsQueueGroup:  es.Get("SVC_NATS_QUEUE", name+"-svc"),
		RequestTimeout:  durationFrom(es, "SVC_REQUEST_TIMEOUT", 2*time.Second),
		ShutdownTimeout: durationFrom(es, "SVC_SHUTDOWN_TIMEOUT", 10*time.Second),
		LogLevel:        es.Get("SVC_LOG_LEVEL", "info"),
		LogDir:          resolveLogDir(firstNonEmpty(os.Getenv("GB_LOG_ROOT"), es.Get("SVC_LOG_DIR", "")), ""),
		LogConsole:      boolFrom(es, "SVC_LOG_CONSOLE", "", true),
		LogAsync:        boolFrom(es, "SVC_LOG_ASYNC", "", true),
		LogMaxSizeMB:    intFrom(es, "SVC_LOG_MAX_SIZE_MB", "", 100),
		LogMaxFiles:     intFrom(es, "SVC_LOG_MAX_FILES", "", 10),
		AdminToken:      es.Get("GB_ADMIN_TOKEN", ""),
		BindIP:          es.Get("GB_BIND_IP", "127.0.0.1"),
		AdvertiseIP:     advertiseIP(nil, es, es.Get("GB_BIND_IP", "127.0.0.1")),
		Group:           -1, // Go 服务不参与分组
		EtcdURL:         es.Get("GB_ETCD_URL", ""),
		LoginRateLimit:  loginRateLimitFrom(es, nil),
	}
	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}

// boolFrom 读取进程环境变量 > config.yml 展开值 > 默认值；非法值回退默认值。
func boolFrom(es envSource, key, raw string, def bool) bool {
	v := strings.TrimSpace(es.Get(key, ""))
	if v == "" {
		v = strings.TrimSpace(raw)
	}
	switch strings.ToLower(v) {
	case "true", "1", "yes", "on":
		return true
	case "false", "0", "no", "off":
		return false
	default:
		return def
	}
}

// intFrom 读取进程环境变量 > config.yml 展开值 > 默认值；非法值返回 -1 交给 Validate 报错。
func intFrom(es envSource, key, raw string, def int) int {
	v := strings.TrimSpace(es.Get(key, ""))
	if v == "" {
		v = strings.TrimSpace(raw)
	}
	if v == "" {
		return def
	}
	n, err := strconv.Atoi(v)
	if err != nil {
		return -1
	}
	return n
}

// loginRateLimitFrom 读取 login.rate_limit.*；SVC_* 环境变量优先于 config.yml，缺省使用历史默认值。
func loginRateLimitFrom(es envSource, flat map[string]string) LoginRateLimitConfig {
	d := DefaultLoginRateLimitConfig()
	return LoginRateLimitConfig{
		LoginIPMax:       intFrom(es, "SVC_LOGIN_IP_LIMIT", flat["login.rate_limit.login_ip.max"], d.LoginIPMax),
		LoginIPWindow:    durationFromValue(es, "SVC_LOGIN_IP_WINDOW", flat["login.rate_limit.login_ip.window"], d.LoginIPWindow),
		LoginUserMax:     intFrom(es, "SVC_LOGIN_USER_LIMIT", flat["login.rate_limit.login_user.max"], d.LoginUserMax),
		LoginUserWindow:  durationFromValue(es, "SVC_LOGIN_USER_WINDOW", flat["login.rate_limit.login_user.window"], d.LoginUserWindow),
		RegisterIPMax:    intFrom(es, "SVC_REGISTER_IP_LIMIT", flat["login.rate_limit.register_ip.max"], d.RegisterIPMax),
		RegisterIPWindow: durationFromValue(es, "SVC_REGISTER_IP_WINDOW", flat["login.rate_limit.register_ip.window"], d.RegisterIPWindow),
	}
}

// durationFromValue 读取进程环境变量 > config.yml 展开值 > 默认值；非法值返回 -1 交给 Validate 报错。
func durationFromValue(es envSource, key, raw string, def time.Duration) time.Duration {
	v := strings.TrimSpace(es.Get(key, ""))
	if v == "" {
		v = strings.TrimSpace(raw)
	}
	if v == "" {
		return def
	}
	d, err := time.ParseDuration(v)
	if err != nil {
		return time.Duration(-1)
	}
	return d
}

func instanceID(es envSource) (int, error) {
	raw := es.Get("GB_INSTANCE_ID", "1")
	id, err := strconv.Atoi(strings.TrimSpace(raw))
	if err != nil || id < 1 || id > maxInstanceID {
		return 0, fmt.Errorf("GB_INSTANCE_ID 非法 %q（应为 1..%d）", raw, maxInstanceID)
	}
	return id, nil
}

// typeSlot 返回连续 APP_TYPE 对应的端口分块槽位（即 appType 本身）。
func typeSlot(appType int) (int, error) {
	if appType <= 0 || appType > maxAppType {
		return 0, fmt.Errorf("config.yml: service_types 的键必须是 APP_TYPE 数值（1..%d），实际 %d", maxAppType, appType)
	}
	return appType, nil
}

func durationFrom(es envSource, key string, def time.Duration) time.Duration {
	raw := strings.TrimSpace(es.Get(key, ""))
	if raw == "" {
		return def
	}
	d, err := time.ParseDuration(raw)
	if err != nil {
		return time.Duration(-1) // 交给 Validate 报错
	}
	return d
}

// resolveLogDir 把相对日志根目录解析为绝对路径，基准是项目（或部署目录）根。
// config.yml 固定位于 <root>/resource/config/config.yml，因此向上三级即为 <root>；
// 与 C++ 侧由 -r 资源根推导项目根一致。纯环境变量模式没有 config.yml，按 cwd 解析。
// 已是绝对路径（含 GB_LOG_ROOT 注入的绝对路径）原样返回；空值表示不写文件。
func resolveLogDir(dir, ymlPath string) string {
	dir = strings.TrimSpace(dir)
	if dir == "" || filepath.IsAbs(dir) {
		return dir
	}
	root := ""
	if ymlPath != "" {
		if abs, err := filepath.Abs(ymlPath); err == nil {
			root = filepath.Dir(filepath.Dir(filepath.Dir(abs)))
		}
	}
	if root == "" {
		if wd, err := os.Getwd(); err == nil {
			root = wd
		}
	}
	if root == "" {
		return dir
	}
	return filepath.Clean(filepath.Join(root, dir))
}

func firstNonEmpty(values ...string) string {
	for _, v := range values {
		if strings.TrimSpace(v) != "" {
			return v
		}
	}
	return ""
}

// advertiseIP 解析对外宣告地址：config.yml 的 advertise_ip > .env 的 GB_ADVERTISE_IP
// > bind_ip；通配地址一律回退为本机回环，避免把 0.0.0.0 注册进 etcd。
func advertiseIP(flat map[string]string, es envSource, bindIP string) string {
	ip := strings.TrimSpace(firstNonEmpty(
		flat["advertise_ip"], es.Get("GB_ADVERTISE_IP", ""), bindIP))
	switch ip {
	case "", "0.0.0.0", "::", "[::]", "::0":
		return "127.0.0.1"
	}
	return ip
}

// deriveDBHTTPAddr 从 config.yml 的端口表推导 C++ db_server 的 HTTP 地址：
// 取 (APP_DB, http, instance_id) 对应端口；bind_ip 为通配地址时本机回环访问。
func deriveDBHTTPAddr(flat map[string]string, endpoints []Endpoint, instanceID int) string {
	port := 0
	for _, e := range endpoints {
		if e.AppType == appconst.AppDB && e.Kind == "http" && e.InstanceID == instanceID {
			port = e.Port
			break
		}
	}
	if port == 0 {
		return ""
	}
	host := strings.TrimSpace(flat["bind_ip"])
	if host == "" || host == "0.0.0.0" || host == "::" {
		host = "127.0.0.1"
	}
	if strings.Contains(host, ":") && !strings.HasPrefix(host, "[") {
		host = "[" + host + "]"
	}
	return fmt.Sprintf("http://%s:%d", host, port)
}

// findDefaultYml 从当前目录逐级向上查找 resource/config/config.yml（最多 6 层）。
func findDefaultYml() string {
	dir, err := os.Getwd()
	if err != nil {
		return ""
	}
	for i := 0; i < 6; i++ {
		candidate := filepath.Join(dir, "resource", "config", "config.yml")
		if st, err := os.Stat(candidate); err == nil && !st.IsDir() {
			return candidate
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			break
		}
		dir = parent
	}
	return ""
}

// flatten 把 YAML 递归压成 "a.b.0" 形式的扁平字符串表（与 C++ Flatten 一致）。
func flatten(prefix string, v interface{}, out map[string]string) {
	key := func(k string) string {
		if prefix == "" {
			return k
		}
		return prefix + "." + k
	}
	switch node := v.(type) {
	case map[string]interface{}:
		for k, child := range node {
			flatten(key(k), child, out)
		}
	case map[interface{}]interface{}:
		for k, child := range node {
			flatten(key(fmt.Sprint(k)), child, out)
		}
	case []interface{}:
		for i, child := range node {
			flatten(key(strconv.Itoa(i)), child, out)
		}
	default:
		if v != nil {
			out[prefix] = fmt.Sprint(v)
		}
	}
}

// expandValue 展开 ${KEY}，可递归，带深度与自引用保护。
func expandValue(raw, path string, es envSource) (string, error) {
	cur := raw
	for depth := 0; depth < maxExpandDepth; depth++ {
		var b strings.Builder
		pos := 0
		replaced := false
		for {
			rel := strings.Index(cur[pos:], "${")
			if rel < 0 {
				b.WriteString(cur[pos:])
				break
			}
			begin := pos + rel
			b.WriteString(cur[pos:begin])
			relEnd := strings.IndexByte(cur[begin+2:], '}')
			if relEnd < 0 {
				return "", fmt.Errorf("config.yml: %s 的 ${ 未闭合", path)
			}
			end := begin + 2 + relEnd
			key := cur[begin+2 : end]
			value, ok := es.Lookup(key)
			if !ok {
				if strings.HasPrefix(key, "GB_MONGO_") {
					// MongoDB 为可选中间件：未定义 GB_MONGO_* 时按空串处理（与 C++ ConfigLoader 一致）
					value = ""
				} else {
					return "", fmt.Errorf("config.yml: %s 引用了未定义的键 ${%s}（请在 .env 中定义，或注入同名进程环境变量；进程 env 优先）", path, key)
				}
			}
			b.WriteString(value)
			replaced = true
			pos = end + 1
		}
		if !replaced {
			return cur, nil
		}
		next := b.String()
		if next == cur {
			return "", fmt.Errorf("config.yml: %s 存在自引用循环: %s", path, cur)
		}
		cur = next
	}
	return "", fmt.Errorf("config.yml: %s 的变量展开超过 %d 层（疑似循环引用）: %s", path, maxExpandDepth, cur)
}

// buildEndpoints 按 (服务类型, 实例号) 分块计算端口并校验全局唯一。
// port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
func buildEndpoints(flat map[string]string) ([]Endpoint, error) {
	stride, err := strconv.Atoi(strings.TrimSpace(flat["port_stride"]))
	if err != nil || stride < 1 || stride > 1000 {
		return nil, fmt.Errorf("config.yml: port_stride 非法 %q（应为 1..1000）", flat["port_stride"])
	}

	portBases := make(map[string]int)
	for path, value := range flat {
		if !strings.HasPrefix(path, "port_bases.") {
			continue
		}
		kind := strings.TrimPrefix(path, "port_bases.")
		if !knownKinds[kind] {
			return nil, fmt.Errorf("config.yml: 未知的 port_bases 端点类别 %q", kind)
		}
		base, err := strconv.Atoi(strings.TrimSpace(value))
		if err != nil || base < 1 || base > 65535 {
			return nil, fmt.Errorf("config.yml: %s 非法: %q（基准端口应为 1..65535）", path, value)
		}
		portBases[kind] = base
	}
	if len(portBases) == 0 {
		return nil, fmt.Errorf("config.yml 缺少 port_bases 端口基准表")
	}

	names := make(map[int]string)
	kinds := make(map[int]map[string]bool)
	for path, value := range flat {
		if !strings.HasPrefix(path, "service_types.") {
			continue
		}
		parts := strings.Split(strings.TrimPrefix(path, "service_types."), ".")
		if len(parts) < 2 {
			continue
		}
		appType, err := strconv.Atoi(parts[0])
		if err != nil {
			return nil, fmt.Errorf("config.yml: service_types 的键必须是 APP_TYPE 数值（1..%d），实际 %q", maxAppType, parts[0])
		}
		if _, err := typeSlot(appType); err != nil {
			return nil, err
		}
		field := parts[1]
		if field == "name" {
			names[appType] = value
			continue
		}
		if field == "kind" {
			continue
		}
		if field == "kinds" {
			if !knownKinds[value] {
				return nil, fmt.Errorf("config.yml: %s 非法端点类别 %q", path, value)
			}
			if kinds[appType] == nil {
				kinds[appType] = make(map[string]bool)
			}
			kinds[appType][value] = true
		} else if knownKinds[field] {
			return nil, fmt.Errorf("config.yml: %s 旧式服务级基准端口已废弃，请改用 port_bases + service_types.<type>.kinds", path)
		}
	}
	if len(names) == 0 {
		return nil, fmt.Errorf("config.yml 缺少 service_types 端口表")
	}
	if strings.TrimSpace(flat["bind_ip"]) == "" {
		return nil, fmt.Errorf("config.yml: bind_ip 为空（应引用 .env 中的 GB_BIND_IP）")
	}

	instances := make(map[string][]int)
	for path, value := range flat {
		if !strings.HasPrefix(path, "instances.") {
			continue
		}
		name := strings.Split(strings.TrimPrefix(path, "instances."), ".")[0]
		id, err := strconv.Atoi(strings.TrimSpace(value))
		if err != nil || id < 1 || id > maxInstanceID {
			return nil, fmt.Errorf("config.yml: %s 非法: %q（实例号应为 1..%d）", path, value, maxInstanceID)
		}
		instances[name] = append(instances[name], id)
	}

	nameToType := make(map[string]int)
	for appType, name := range names {
		nameToType[name] = appType
	}

	used := make(map[int]Endpoint)
	endpoints := make([]Endpoint, 0)
	for name, ids := range instances {
		appType, ok := nameToType[name]
		if !ok {
			return nil, fmt.Errorf("config.yml: instances.%s 未在 service_types 中登记（未知的 app_type）", name)
		}
		slot, err := typeSlot(appType)
		if err != nil {
			return nil, err
		}
		for _, id := range ids {
			for kind := range kinds[appType] {
				base, ok := portBases[kind]
				if !ok {
					return nil, fmt.Errorf("config.yml: %s 声明了 %s 端点，但 port_bases 未配置该类别基准端口", name, kind)
				}
				port := base + slot*stride + (id - 1)
				if port < 1 || port > 65535 {
					return nil, fmt.Errorf("config.yml: %s[%d].%s 端口越界: %d", name, id, kind, port)
				}
				e := Endpoint{AppType: appType, Service: name, Kind: kind, InstanceID: id, Port: port}
				if prev, ok := used[port]; ok {
					return nil, fmt.Errorf("config.yml: 端口冲突 %d — %s 与 %s（请调整 port_bases / port_stride / instances）", port, prev, e)
				}
				used[port] = e
				endpoints = append(endpoints, e)
			}
		}
	}
	return endpoints, nil
}
