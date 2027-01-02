// Package config 负责服务的全部配置。
//
// 配置体系与 C++ 侧一致：resource/config/.env 存敏感信息，resource/config/config.yml 存结构，
// yml 里用 ${KEY} 引用 .env；进程环境变量优先、.env 兜底，缺 key 立即 fail-fast。
// 端口 = port_bases[kind] + app_type * port_stride + (instance_id - 1)；app_type 与
// C++ APP_TYPE 连续枚举一致（1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat）。
// 找不到 config.yml 时回退到纯环境变量模式，保证服务可独立运行。
package config

import (
	"fmt"
	"net/url"
	"os"
	"strconv"
	"strings"
	"time"
)

// LoginRateLimitConfig 是 Go login 入口的进程内固定窗口限流配置。
// max 为 0 表示关闭对应限流；window 必须大于 0。
type LoginRateLimitConfig struct {
	LoginIPMax       int
	LoginIPWindow    time.Duration
	LoginUserMax     int
	LoginUserWindow  time.Duration
	RegisterIPMax    int
	RegisterIPWindow time.Duration
}

// DefaultLoginRateLimitConfig 返回与历史硬编码一致的默认限流值：
// 登录 30 次/分钟/IP、10 次/分钟/用户名，注册 10 次/分钟/IP。
func DefaultLoginRateLimitConfig() LoginRateLimitConfig {
	return LoginRateLimitConfig{
		LoginIPMax:       30,
		LoginIPWindow:    time.Minute,
		LoginUserMax:     10,
		LoginUserWindow:  time.Minute,
		RegisterIPMax:    10,
		RegisterIPWindow: time.Minute,
	}
}

// Config 是服务运行所需的全部配置。
type Config struct {
	// AppType 服务类型（对应 C++ APP_TYPE 连续枚举），直接作为端口分块槽位。
	AppType int
	// ServiceName 服务名，用于 NATS 客户端名称、日志字段、HTTP 响应头。
	ServiceName string
	// Cluster 集群标识（config.yml 的 cluster，引用 GB_CLUSTER）：
	// 统一驱动 NATS subject/队列前缀、etcd 键前缀以及各中间件的集群隔离。
	// 规则 ^[a-z][a-z0-9_]{0,30}$，不得为广播保留词 broadcast/group/all。
	Cluster string
	// ServiceID 当前实例号（1..100），HTTPAddr 的端口按 (AppType, ServiceID) 分块计算。
	ServiceID int
	// HTTPAddr HTTP 监听地址，例如 ":18500"。
	HTTPAddr string
	// NatsURL NATS 服务地址，例如 "nats://127.0.0.1:4222"（支持逗号分隔多个）。
	NatsURL string
	// NatsQueueGroup NATS 队列组名，同一服务的多实例共享同一个组名做负载均衡。
	NatsQueueGroup string
	// RequestTimeout 一次 NATS 请求（同步命令）的超时时间。
	RequestTimeout time.Duration
	// ShutdownTimeout 优雅退出时等待在途请求与 NATS 排空的上限。
	ShutdownTimeout time.Duration
	// LogLevel 日志级别：debug / info / warn / error（config.yml 的 log.level）。
	LogLevel string
	// LogDir 日志根目录，为空表示不写文件；GB_LOG_ROOT 环境变量优先于它。
	// 实际文件为 <LogDir>/<service>/<service><instance>_<YYYYMMDD_HHMMSS>.log。
	// LogConsole / LogAsync 控制双写与异步刷盘；LogMaxSizeMB / LogMaxFiles
	// 为 lumberjack 轮转参数，均与 C++ 共用 config.yml 的 log: 段。
	LogDir       string
	LogConsole   bool
	LogAsync     bool
	LogMaxSizeMB int
	LogMaxFiles  int
	// AdminToken 与 C++ 共用 admin.token，用于 /metrics 与 /admin/log/level 的 Bearer 鉴权。
	// 必须非空且不少于 minAdminTokenLen 个字符（与 C++ kMinAdminTokenLength 一致），
	// 否则启动校验失败，避免管理面静默免鉴权。
	AdminToken string
	// BindIP 来自 config.yml 的 bind_ip（${GB_BIND_IP}），通配地址只用于监听语义。
	BindIP string
	// AdvertiseIP 来自 config.yml 的 advertise_ip（${GB_ADVERTISE_IP}），用于 etcd 服务注册地址；
	// 必须是具体可达 IP，未配置时回退 BindIP，通配地址回退为 127.0.0.1。
	AdvertiseIP string
	// Group 当前实例所属分组，用于 etcd 分组键注册；Go 服务不参与分组，
	// 固定为 -1（不写组键）。game/gateway 的组号由 C++ 启动参数 -g 指定。
	Group int
	// EtcdURL etcd 端点（config.yml 的 etcd.url / GB_ETCD_URL），为空时不启用 Go etcd 模块。
	// 支持逗号分隔多个端点。
	EtcdURL string
	// DBHTTPAddr 旧版 login 通过 HTTP 调 db_server 用的上游地址（如 "http://127.0.0.1:20100"）。
	// login 已改成走 NATS，这个字段只为兼容旧配置保留，新代码不要再依赖它。
	DBHTTPAddr string
	// LoginRateLimit 是 Go login 的按 IP/用户名的进程内限流配置。
	LoginRateLimit LoginRateLimitConfig
	// ConfigPath / EnvPath 实际使用的配置文件路径（便于日志与排障）。
	ConfigPath string
	EnvPath    string
}

// Validate 校验配置，错误信息直接指出非法项，便于启动时快速定位。
func (c Config) Validate() error {
	if c.AppType < 1 || c.AppType > maxAppType {
		return fmt.Errorf("APP_TYPE 非法 %d（应为 1..%d）", c.AppType, maxAppType)
	}
	if strings.TrimSpace(c.ServiceName) == "" {
		return fmt.Errorf("SVC_NAME 不能为空")
	}
	if err := ValidateClusterName(c.Cluster); err != nil {
		return err
	}
	if c.ServiceID < 1 || c.ServiceID > maxInstanceID {
		return fmt.Errorf("GB_INSTANCE_ID 非法 %d（应为 1..%d）", c.ServiceID, maxInstanceID)
	}
	if strings.TrimSpace(c.HTTPAddr) == "" {
		return fmt.Errorf("SVC_HTTP_ADDR 不能为空")
	}
	if _, _, err := splitHostPort(c.HTTPAddr); err != nil {
		return fmt.Errorf("SVC_HTTP_ADDR 非法 %q: %w", c.HTTPAddr, err)
	}
	natsURLs := strings.Split(c.NatsURL, ",")
	if len(natsURLs) == 0 {
		return fmt.Errorf("SVC_NATS_URL 不能为空")
	}
	for _, raw := range natsURLs {
		raw = strings.TrimSpace(raw)
		if raw == "" {
			return fmt.Errorf("SVC_NATS_URL 含空地址: %q", c.NatsURL)
		}
		u, err := url.Parse(raw)
		if err != nil || u.Scheme == "" || u.Host == "" {
			return fmt.Errorf("SVC_NATS_URL 非法 %q（期望形如 nats://host:4222）", raw)
		}
		switch u.Scheme {
		case "nats", "tls", "ws", "wss":
		default:
			return fmt.Errorf("SVC_NATS_URL 不支持的协议 %q", u.Scheme)
		}
	}
	if strings.TrimSpace(c.NatsQueueGroup) == "" {
		return fmt.Errorf("SVC_NATS_QUEUE 不能为空")
	}
	if c.RequestTimeout <= 0 {
		return fmt.Errorf("SVC_REQUEST_TIMEOUT 必须大于 0，当前 %s", c.RequestTimeout)
	}
	if c.ShutdownTimeout <= 0 {
		return fmt.Errorf("SVC_SHUTDOWN_TIMEOUT 必须大于 0，当前 %s", c.ShutdownTimeout)
	}
	switch strings.ToLower(c.LogLevel) {
	case "debug", "info", "warn", "error":
	default:
		return fmt.Errorf("SVC_LOG_LEVEL 非法 %q（可选 debug/info/warn/error）", c.LogLevel)
	}
	if c.LogMaxSizeMB < 1 || c.LogMaxSizeMB > 4096 {
		return fmt.Errorf("SVC_LOG_MAX_SIZE_MB 非法 %d（应为 1..4096）", c.LogMaxSizeMB)
	}
	if c.LogMaxFiles < 0 || c.LogMaxFiles > 100 {
		return fmt.Errorf("SVC_LOG_MAX_FILES 非法 %d（应为 0..100）", c.LogMaxFiles)
	}
	if c.DBHTTPAddr != "" {
		u, err := url.Parse(c.DBHTTPAddr)
		if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Host == "" {
			return fmt.Errorf("GB_LOGIN_DB_HTTP_ADDR 非法 %q（期望 http://host:port）", c.DBHTTPAddr)
		}
	}
	if err := validateLoginRateLimit(c.LoginRateLimit); err != nil {
		return err
	}
	if token := strings.TrimSpace(c.AdminToken); len(token) < minAdminTokenLen {
		return fmt.Errorf("admin.token（GB_ADMIN_TOKEN）不能为空且至少 %d 个字符，当前长度 %d",
			minAdminTokenLen, len(token))
	}
	return nil
}

func validateLoginRateLimit(c LoginRateLimitConfig) error {
	limits := []struct {
		name   string
		max    int
		window time.Duration
	}{
		{"login_ip", c.LoginIPMax, c.LoginIPWindow},
		{"login_user", c.LoginUserMax, c.LoginUserWindow},
		{"register_ip", c.RegisterIPMax, c.RegisterIPWindow},
	}
	for _, item := range limits {
		if item.max < 0 {
			return fmt.Errorf("login.rate_limit.%s.max 不能为负数（当前 %d；0 表示关闭该限流）",
				item.name, item.max)
		}
		if item.window <= 0 {
			return fmt.Errorf("login.rate_limit.%s.window 必须大于 0（当前 %s；可用 1m、30s 等）",
				item.name, item.window)
		}
	}
	return nil
}

// minAdminTokenLen 与 C++ 侧 kMinAdminTokenLength 保持一致。
const minAdminTokenLen = 16

// ValidateClusterName 校验集群名（与 C++ IsValidClusterName 同规则）：
// ^[a-z][a-z0-9_]{0,30}$，且不得为 NATS 保留词 broadcast / group / all。
func ValidateClusterName(name string) error {
	if name == "" {
		return fmt.Errorf("cluster 为空（应引用 .env 中的 GB_CLUSTER，如 win_dev / linux_dev）")
	}
	if len(name) > 31 {
		return fmt.Errorf("cluster 过长: %q（最多 31 字符）", name)
	}
	if name[0] < 'a' || name[0] > 'z' {
		return fmt.Errorf("cluster 非法: %q（首字符须为小写字母 a-z）", name)
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		ok := (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'
		if !ok {
			return fmt.Errorf("cluster 非法: %q（只允许小写字母、数字、下划线，且不能含 . * > 与空白）", name)
		}
	}
	switch name {
	case "broadcast", "group", "all":
		return fmt.Errorf("cluster 非法: %q（不得使用 NATS 保留词 broadcast/group/all）", name)
	}
	return nil
}

// env 读取环境变量，缺省或空白时返回默认值（纯 env 回退模式使用）。
func env(key, def string) string {
	if v := strings.TrimSpace(os.Getenv(key)); v != "" {
		return v
	}
	return def
}

// envDuration 解析 Go duration 字符串（如 "2s"、"500ms"）；
// 解析失败时保留非法原文交给 Validate 报错，避免静默回退默认值。
func envDuration(key string, def time.Duration) time.Duration {
	raw := strings.TrimSpace(os.Getenv(key))
	if raw == "" {
		return def
	}
	d, err := time.ParseDuration(raw)
	if err != nil {
		return time.Duration(-1)
	}
	return d
}

// splitHostPort 校验 host:port 形式；端口必须是 0-65535 的整数。
func splitHostPort(addr string) (string, uint16, error) {
	idx := strings.LastIndex(addr, ":")
	if idx < 0 {
		return "", 0, fmt.Errorf("缺少 :port")
	}
	host := strings.Trim(addr[:idx], "[]")
	portStr := addr[idx+1:]
	port, err := strconv.ParseUint(portStr, 10, 16)
	if err != nil {
		return "", 0, fmt.Errorf("端口 %q 非法", portStr)
	}
	return host, uint16(port), nil
}
