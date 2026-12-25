// Package config 负责服务的全部配置。
//
// 配置体系与 C++ 侧一致：res/config/.env 存敏感信息，res/config/config.yml 存结构，
// yml 里用 ${KEY} 引用 .env；进程环境变量优先、.env 兜底，缺 key 立即 fail-fast。
// 端口 = port_bases[kind] + type_slot(app_type) * port_stride + (instance_id - 1)；Go 服务用 app_type=256。
// 找不到 config.yml 时回退到纯环境变量模式，保证模板可独立运行。
package config

import (
	"fmt"
	"net/url"
	"os"
	"strconv"
	"strings"
	"time"
)

// Config 是服务运行所需的全部配置。
type Config struct {
	// ServiceName 服务名，用于 NATS 客户端名称、日志字段、HTTP 响应头。
	ServiceName string
	// ServiceID 当前实例号（1..100），HTTPAddr 的端口按 (app_type=256, ServiceID) 分块计算。
	ServiceID int
	// HTTPAddr HTTP 监听地址，例如 ":18800"。
	HTTPAddr string
	// NatsURL NATS 服务地址，例如 "nats://127.0.0.1:4222"（支持逗号分隔多个）。
	NatsURL string
	// NatsQueueGroup NATS 队列组名，同一服务的多实例共享同一个组名做负载均衡。
	NatsQueueGroup string
	// RequestTimeout 一次 NATS 请求（同步命令）的超时时间。
	RequestTimeout time.Duration
	// ShutdownTimeout 优雅退出时等待在途请求与 NATS 排空的上限。
	ShutdownTimeout time.Duration
	// LogLevel 日志级别：debug / info / warn / error。
	LogLevel string
	// ConfigPath / EnvPath 实际使用的配置文件路径（便于日志与排障）。
	ConfigPath string
	EnvPath    string
}

// Validate 校验配置，错误信息直接指出非法项，便于启动时快速定位。
func (c Config) Validate() error {
	if strings.TrimSpace(c.ServiceName) == "" {
		return fmt.Errorf("SVC_NAME 不能为空")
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
