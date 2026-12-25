package config

// loader.go — 统一配置加载：.env → config.yml → ${KEY} 展开 → 端口表 → 校验。
// 语义与 C++ 侧 src/misc/config_loader.* 保持一致；取值优先级：进程环境变量 > .env。

import (
	"fmt"
	"math/bits"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"gopkg.in/yaml.v3"
)

const (
	maxExpandDepth = 8
	goAppType      = 256 // Go 服务在 service_types 中的保留键
	portStride     = 100 // 每个服务类型预留 100 个端口
	maxInstanceID  = 100 // 实例号 1..100
)

var knownKinds = map[string]bool{"tcp": true, "http": true, "admin": true, "go_http": true}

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
// 找不到 config.yml 时回退到纯环境变量模式（模板可独立运行）。
func Load() (Config, error) {
	yml := os.Getenv("GB_CONFIG_FILE")
	if yml == "" {
		yml = findDefaultYml()
	}
	if yml == "" {
		return loadFromEnvOnly()
	}
	envPath := os.Getenv("GB_ENV_FILE")
	if envPath == "" {
		envPath = filepath.Join(filepath.Dir(yml), ".env")
	}
	return LoadFrom(yml, envPath)
}

// LoadFrom 显式指定 config.yml 与 .env 路径加载（部署生成器与测试使用）。
func LoadFrom(ymlPath, envPath string) (Config, error) {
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

	cfg := Config{ConfigPath: ymlPath, EnvPath: envPath}
	cfg.ServiceID, err = instanceID(es)
	if err != nil {
		return Config{}, err
	}
	// Go 服务端口：必须与 C++ 侧同一张端口表中 app_type=256 的 go_http 基准一致
	port := 0
	for _, e := range endpoints {
		if e.AppType == goAppType && e.Kind == "go_http" && e.InstanceID == cfg.ServiceID {
			port = e.Port
			break
		}
	}
	if port == 0 {
		return Config{}, fmt.Errorf("config.yml 未找到端点: app_type=256, kind=go_http, instance_id=%d", cfg.ServiceID)
	}
	cfg.HTTPAddr = ":" + strconv.Itoa(port)

	cfg.ServiceName = es.Get("SVC_NAME", firstNonEmpty(flat["service_types.256.name"], "template"))
	cfg.NatsURL = firstNonEmpty(flat["nats.url"], es.Get("SVC_NATS_URL", "nats://127.0.0.1:4222"))
	cfg.NatsQueueGroup = es.Get("SVC_NATS_QUEUE", "template-svc")
	cfg.LogLevel = es.Get("SVC_LOG_LEVEL", "info")
	cfg.RequestTimeout = durationFrom(es, "SVC_REQUEST_TIMEOUT", 2*time.Second)
	cfg.ShutdownTimeout = durationFrom(es, "SVC_SHUTDOWN_TIMEOUT", 10*time.Second)

	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}

// loadFromEnvOnly 是 config.yml 不存在时的回退路径（保留模板独立运行能力）。
func loadFromEnvOnly() (Config, error) {
	es := envSource{file: map[string]string{}}
	id, err := instanceID(es)
	if err != nil {
		return Config{}, err
	}
	cfg := Config{
		ServiceID:       id,
		ServiceName:     es.Get("SVC_NAME", "template"),
		HTTPAddr:        es.Get("SVC_HTTP_ADDR", ":8080"),
		NatsURL:         es.Get("SVC_NATS_URL", "nats://127.0.0.1:4222"),
		NatsQueueGroup:  es.Get("SVC_NATS_QUEUE", "template-svc"),
		RequestTimeout:  durationFrom(es, "SVC_REQUEST_TIMEOUT", 2*time.Second),
		ShutdownTimeout: durationFrom(es, "SVC_SHUTDOWN_TIMEOUT", 10*time.Second),
		LogLevel:        es.Get("SVC_LOG_LEVEL", "info"),
	}
	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}

func instanceID(es envSource) (int, error) {
	raw := es.Get("GB_INSTANCE_ID", "1")
	id, err := strconv.Atoi(strings.TrimSpace(raw))
	if err != nil || id < 1 || id > maxInstanceID {
		return 0, fmt.Errorf("GB_INSTANCE_ID 非法 %q（应为 1..%d）", raw, maxInstanceID)
	}
	return id, nil
}

// typeSlot 返回 APP_TYPE 中唯一 bit 的序号：1→0, 8→3, 32→5, 128→7, 256→8。
func typeSlot(appType int) (int, error) {
	if appType <= 0 || appType > 256 || (appType&(appType-1)) != 0 {
		return 0, fmt.Errorf("config.yml: service_types 的键必须是单个 APP_TYPE bit（1..256），实际 %d", appType)
	}
	return bits.TrailingZeros(uint(appType)), nil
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

func firstNonEmpty(values ...string) string {
	for _, v := range values {
		if strings.TrimSpace(v) != "" {
			return v
		}
	}
	return ""
}

// findDefaultYml 从当前目录逐级向上查找 res/config/config.yml（最多 6 层）。
func findDefaultYml() string {
	dir, err := os.Getwd()
	if err != nil {
		return ""
	}
	for i := 0; i < 6; i++ {
		candidate := filepath.Join(dir, "res", "config", "config.yml")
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
				return "", fmt.Errorf("config.yml: %s 引用了未定义的键 ${%s}（请在 .env 中定义，或注入同名进程环境变量；进程 env 优先）", path, key)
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
// port = port_bases[kind] + type_slot(app_type) * port_stride + (instance_id - 1)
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
			return nil, fmt.Errorf("config.yml: service_types 的键必须是单个 APP_TYPE bit（1..256），实际 %q", parts[0])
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
