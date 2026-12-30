// Package httpapi 提供公共 HTTP 接入层：健康检查、请求 ID、访问日志、panic 恢复、
// 请求体上限、NATS 错误码映射与通用 JSON 响应。
// 业务路由由各服务模块通过 Mux() 注册，公共层不写任何业务逻辑。
package httpapi

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"

	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
)

// MaxBodyBytes 限制请求体大小，防止大包拖垮内存（默认 1 MiB）。
const MaxBodyBytes = 1 << 20

// Caller 是 HTTP 层依赖的 NATS 能力子集，便于单测注入假实现。
type Caller interface {
	Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error)
	PublishEvent(subject string, msgType uint32, body []byte) error
	Ready() error
	Status() string
}

// HTTPRecorder 是可选的指标埋点接口（由 metrics.Registry 实现），
// 公共层只依赖接口，不依赖 Prometheus 具体库。
type HTTPRecorder interface {
	IncInFlight()
	DecInFlight()
	ObserveHTTP(method, route string, code int, seconds float64)
}

// LevelController 是运行时日志级别控制器接口（由 logging.Controller 实现）。
type LevelController interface {
	Level() string
	SetLevel(string) error
}

// Server 组装公共路由与中间件，并向业务模块暴露路由表。
type Server struct {
	log         *slog.Logger
	serviceName string
	caller      Caller
	mux         *http.ServeMux
	recorder    HTTPRecorder
	levelCtl    LevelController
	adminToken  string
}

// New 构造 HTTP 入口；返回的 Server 已注册 /healthz 与 /readyz。
func New(log *slog.Logger, serviceName string, caller Caller) *Server {
	s := &Server{
		log:         log.With("component", "http"),
		serviceName: serviceName,
		caller:      caller,
		mux:         http.NewServeMux(),
	}
	s.mux.HandleFunc("GET /healthz", s.handleHealthz)
	s.mux.HandleFunc("GET /readyz", s.handleReadyz)
	return s
}

// Mux 返回公共路由表，模块在此注册自己的 HTTP 接口与 webhook；
// lifecycle 也用它挂 /metrics（由 metrics.Registry.Handler 提供）。
func (s *Server) Mux() *http.ServeMux { return s.mux }

// Configure 注入可选的指标记录器与运行时日志级别控制器，
// 并注册 /admin/log/level（对齐 C++ admin 面；adminToken 为空时一律拒绝，fail-closed）。
// 必须在 Handler() 首次调用前执行。
func (s *Server) Configure(rec HTTPRecorder, ctl LevelController, adminToken string) {
	s.recorder = rec
	s.levelCtl = ctl
	s.adminToken = adminToken
	if ctl != nil {
		s.mux.HandleFunc("GET /admin/log/level", s.handleGetLogLevel)
		s.mux.HandleFunc("POST /admin/log/level", s.handleSetLogLevel)
	}
}

// Handler 返回带中间件的完整 http.Handler（request_id → 访问日志 → panic 恢复 → 路由）。
func (s *Server) Handler() http.Handler {
	var h http.Handler = s.mux
	h = withRecovery(s.log, h)
	h = withAccessLog(s.log, s.recorder, h)
	h = withRequestID(h)
	return h
}

type response struct {
	Code int    `json:"code"`
	Msg  string `json:"msg"`
	Data any    `json:"data,omitempty"`
}

// WriteJSON 输出统一 JSON 响应。
func WriteJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

// WriteError 输出统一错误响应。
func WriteError(w http.ResponseWriter, status int, msg string) {
	WriteJSON(w, status, response{Code: status, Msg: msg})
}

// ReadBody 读取受限长度的请求体；过大时写 413 并返回 false。
func ReadBody(w http.ResponseWriter, r *http.Request) ([]byte, bool) {
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, MaxBodyBytes))
	if err != nil {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			WriteError(w, http.StatusRequestEntityTooLarge, "请求体超过 1MiB 上限")
			return nil, false
		}
		WriteError(w, http.StatusBadRequest, "读取请求体失败")
		return nil, false
	}
	return body, true
}

// WriteCallError 将 NATS 调用错误映射为 HTTP 状态码：
// 超时 → 504，无响应者或未连接 → 503，其他 → 502。
func WriteCallError(log *slog.Logger, w http.ResponseWriter, r *http.Request, op string, err error) {
	status := http.StatusBadGateway
	msg := "下游调用失败"
	switch {
	case errors.Is(err, natsclient.ErrTimeout):
		status = http.StatusGatewayTimeout
		msg = "下游调用超时"
	case errors.Is(err, natsclient.ErrNoResponders), errors.Is(err, natsclient.ErrUnavailable):
		status = http.StatusServiceUnavailable
		msg = "下游服务不可用"
	}
	log.Warn("下游调用失败",
		"op", op, "status", status, "err", err, "request_id", requestIDFrom(r.Context()),
	)
	WriteError(w, status, msg)
}

// WriteRaw 返回下游原始字节：合法 JSON 按 JSON 返回，否则按二进制流返回。
func WriteRaw(w http.ResponseWriter, status int, body []byte) {
	if json.Valid(body) {
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
	} else {
		w.Header().Set("Content-Type", "application/octet-stream")
	}
	w.WriteHeader(status)
	_, _ = w.Write(body)
}

// handleHealthz 存活探针：进程能处理请求即返回 200，不检查下游依赖。
func (s *Server) handleHealthz(w http.ResponseWriter, r *http.Request) {
	WriteJSON(w, http.StatusOK, response{
		Code: 0,
		Msg:  "ok",
		Data: map[string]any{"service": s.serviceName},
	})
}

// handleReadyz 就绪探针：NATS 处于 CONNECTED 才返回 200，否则 503。
func (s *Server) handleReadyz(w http.ResponseWriter, r *http.Request) {
	if err := s.caller.Ready(); err != nil {
		WriteJSON(w, http.StatusServiceUnavailable, response{
			Code: http.StatusServiceUnavailable,
			Msg:  "not ready",
			Data: map[string]any{"nats": s.caller.Status()},
		})
		return
	}
	WriteJSON(w, http.StatusOK, response{
		Code: 0,
		Msg:  "ready",
		Data: map[string]any{"nats": s.caller.Status()},
	})
}

// authorized 校验 admin 面 Bearer token；未配置 token 时一律拒绝（fail-closed），
// 不再静默免鉴权。
func (s *Server) authorized(r *http.Request) bool {
	if s.adminToken == "" {
		return false
	}
	return subtle.ConstantTimeCompare(
		[]byte(r.Header.Get("Authorization")),
		[]byte("Bearer "+s.adminToken),
	) == 1
}

type logLevelRequest struct {
	Level string `json:"level"`
}

// handleGetLogLevel 返回当前日志级别，供运维核对运行时改级别结果。
func (s *Server) handleGetLogLevel(w http.ResponseWriter, r *http.Request) {
	if !s.authorized(r) {
		WriteError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	WriteJSON(w, http.StatusOK, response{
		Code: 0, Msg: "ok", Data: map[string]any{"level": s.levelCtl.Level()},
	})
}

// handleSetLogLevel 运行时改日志级别（对齐 C++ /admin/log/level），支持 JSON body 或 ?level=。
func (s *Server) handleSetLogLevel(w http.ResponseWriter, r *http.Request) {
	if !s.authorized(r) {
		s.log.Warn("[Admin] op=log.level", "remote", r.RemoteAddr, "result", "unauthorized")
		WriteError(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	level := ""
	if body, ok := ReadBody(w, r); ok {
		var req logLevelRequest
		if err := json.Unmarshal(body, &req); err == nil {
			level = req.Level
		}
	}
	if level == "" {
		level = r.URL.Query().Get("level")
	}
	if level == "" {
		WriteError(w, http.StatusBadRequest, "缺少 level")
		return
	}
	if err := s.levelCtl.SetLevel(level); err != nil {
		s.log.Warn("[Admin] op=log.level", "remote", r.RemoteAddr, "result", "bad_request", "err", err)
		WriteError(w, http.StatusBadRequest, err.Error())
		return
	}
	s.log.Info("[Admin] op=log.level", "remote", r.RemoteAddr,
		"level", s.levelCtl.Level(), "result", "ok")
	WriteJSON(w, http.StatusOK, response{
		Code: 0, Msg: "ok", Data: map[string]any{"level": s.levelCtl.Level()},
	})
}
