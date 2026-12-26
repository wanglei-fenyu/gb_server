package httpapi

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"log/slog"
	"net/http"
	"runtime/debug"
	"strings"
	"time"
)

type ctxKey int

const requestIDKey ctxKey = iota

// requestIDFrom 取出本次请求的追踪 ID（无则返回空串）。
func requestIDFrom(ctx context.Context) string {
	v, _ := ctx.Value(requestIDKey).(string)
	return v
}

// statusRecorder 记录响应状态码与字节数，供访问日志使用。
type statusRecorder struct {
	http.ResponseWriter
	status int
	bytes  int
}

func (s *statusRecorder) WriteHeader(code int) {
	s.status = code
	s.ResponseWriter.WriteHeader(code)
}

func (s *statusRecorder) Write(p []byte) (int, error) {
	if s.status == 0 {
		s.status = http.StatusOK
	}
	n, err := s.ResponseWriter.Write(p)
	s.bytes += n
	return n, err
}

// withRequestID 透传或生成 X-Request-ID，写入响应头与日志上下文。
func withRequestID(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		id := r.Header.Get("X-Request-ID")
		if id == "" || len(id) > 64 {
			var b [8]byte
			_, _ = rand.Read(b[:])
			id = hex.EncodeToString(b[:])
		}
		w.Header().Set("X-Request-ID", id)
		ctx := context.WithValue(r.Context(), requestIDKey, id)
		next.ServeHTTP(w, r.WithContext(ctx))
	})
}

// withRecovery 拦住 handler 内 panic，记录堆栈并返回 500，避免整个进程退出。
func withRecovery(log *slog.Logger, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			if rec := recover(); rec != nil {
				log.Error("HTTP handler panic",
					"panic", rec,
					"path", r.URL.Path,
					"request_id", requestIDFrom(r.Context()),
					"stack", string(debug.Stack()),
				)
				WriteJSON(w, http.StatusInternalServerError, response{
					Code: http.StatusInternalServerError,
					Msg:  "internal server error",
				})
			}
		}()
		next.ServeHTTP(w, r)
	})
}

// withAccessLog 输出结构化访问日志（method/path/status/bytes/耗时/request_id），
// 并在配置指标记录器时记录 in-flight、请求数与耗时直方图。
func withAccessLog(log *slog.Logger, m HTTPRecorder, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		start := time.Now()
		if m != nil {
			m.IncInFlight()
			defer m.DecInFlight()
		}
		sr := &statusRecorder{ResponseWriter: w}
		next.ServeHTTP(sr, r)
		if sr.status == 0 {
			sr.status = http.StatusOK
		}
		duration := time.Since(start)
		if m != nil {
			m.ObserveHTTP(r.Method, routeOf(r), sr.status, duration.Seconds())
		}
		log.Info("http access",
			"method", r.Method,
			"path", r.URL.Path,
			"status", sr.status,
			"bytes", sr.bytes,
			"duration_ms", duration.Milliseconds(),
			"remote", r.RemoteAddr,
			"request_id", requestIDFrom(r.Context()),
		)
	})
}

// routeOf 生成低基数的指标标签：优先用 ServeMux 的注册模式（如 "POST /api/v1/chat/message"），
// 否则归一化路径里的长串/纯数字段，避免 webhook channel、ID 等撑爆标签基数。
func routeOf(r *http.Request) string {
	if r.Pattern != "" {
		// ServeMux 的 pattern 形如 "GET /healthz"，method 已有独立标签，去掉前缀避免冗余。
		if i := strings.IndexByte(r.Pattern, ' '); i >= 0 {
			return r.Pattern[i+1:]
		}
		return r.Pattern
	}
	parts := strings.Split(r.URL.Path, "/")
	for i, p := range parts {
		if p == "" {
			continue
		}
		if len(p) > 24 || allDigits(p) {
			parts[i] = "{id}"
		}
	}
	return strings.Join(parts, "/")
}

func allDigits(s string) bool {
	for _, c := range s {
		if c < '0' || c > '9' {
			return false
		}
	}
	return s != ""
}
