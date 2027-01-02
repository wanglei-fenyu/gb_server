package login

import (
	"net"
	"sync"
	"time"

	"gbserver/go_services/internal/common/config"
)

// 登录/注册入口限流（进程内有界固定窗口）。
//
// 设计约束：
//   - 表满时拒绝新 key，绝不整体清空（否则灌满随机 key 即可重置所有计数）；
//   - 只使用 TCP 对端地址，不信任 X-Forwarded-For（无代理配置时不引入可伪造维度），
//     多实例部署时为每实例独立额度，db 侧仍是权威校验方；
//   - 窗口/阈值来自 config.yml 的 login.rate_limit.*（可被 SVC_* 覆盖）；
//     max=0 表示关闭对应限流，window 必须大于 0。

const (
	loginLimiterMaxKeys    = 100000
	registerLimiterMaxKeys = 100000
)

type rateWindow struct {
	max    int
	window time.Duration
}

type rateLimits struct {
	loginIP    rateWindow
	loginUser  rateWindow
	registerIP rateWindow
}

func defaultRateLimits() rateLimits {
	return rateLimitsFromConfig(config.LoginRateLimitConfig{})
}

// rateLimitsFromConfig 把配置转成限流阈值；window<=0 视为未配置并使用默认值，
// max=0 是显式关闭该维度限流。
func rateLimitsFromConfig(c config.LoginRateLimitConfig) rateLimits {
	d := config.DefaultLoginRateLimitConfig()
	return rateLimits{
		loginIP:    normalizeRateWindow(c.LoginIPMax, c.LoginIPWindow, d.LoginIPMax, d.LoginIPWindow),
		loginUser:  normalizeRateWindow(c.LoginUserMax, c.LoginUserWindow, d.LoginUserMax, d.LoginUserWindow),
		registerIP: normalizeRateWindow(c.RegisterIPMax, c.RegisterIPWindow, d.RegisterIPMax, d.RegisterIPWindow),
	}
}

func normalizeRateWindow(max int, window time.Duration, defMax int, defWindow time.Duration) rateWindow {
	if window <= 0 {
		return rateWindow{max: defMax, window: defWindow}
	}
	return rateWindow{max: max, window: window}
}

type rateEntry struct {
	windowStart time.Time
	count       int
}

// fixedWindowLimiter 是有界固定窗口限流器，方法可在多个 HTTP 处理协程间并发调用。
type fixedWindowLimiter struct {
	mu      sync.Mutex
	maxKeys int
	now     func() time.Time
	entries map[string]rateEntry
}

func newFixedWindowLimiter(maxKeys int) *fixedWindowLimiter {
	if maxKeys <= 0 {
		maxKeys = 1
	}
	return &fixedWindowLimiter{maxKeys: maxKeys, now: time.Now, entries: make(map[string]rateEntry)}
}

// allow 在 key 的当前窗口计数未达到 limit 时放行并计数；
// 表满且清理过期后仍无空间时，拒绝新 key（不清理已有 key 的计数）。
func (l *fixedWindowLimiter) allow(key string, limit int, window time.Duration) bool {
	if key == "" || limit <= 0 || window <= 0 {
		return false
	}
	l.mu.Lock()
	defer l.mu.Unlock()
	now := l.now()
	start := now.Add(-window)
	if e, ok := l.entries[key]; ok {
		if now.Sub(e.windowStart) >= window {
			l.entries[key] = rateEntry{windowStart: now, count: 1}
			return true
		}
		if e.count >= limit {
			return false
		}
		e.count++
		l.entries[key] = e
		return true
	}
	if len(l.entries) >= l.maxKeys {
		for k, e := range l.entries {
			if e.windowStart.Before(start) || e.windowStart.Equal(start) {
				delete(l.entries, k)
			}
		}
		if len(l.entries) >= l.maxKeys {
			return false
		}
	}
	l.entries[key] = rateEntry{windowStart: now, count: 1}
	return true
}

// clientAddress 取 TCP 对端 IP；RemoteAddr 通常为 "ip:port"，解析失败时退回原串。
func clientAddress(remoteAddr string) string {
	if remoteAddr == "" {
		return "unknown"
	}
	if host, _, err := net.SplitHostPort(remoteAddr); err == nil && host != "" {
		return host
	}
	return remoteAddr
}
