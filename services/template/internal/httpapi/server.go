// Package httpapi 提供服务的 HTTP 接入层：健康检查、内部查询与回调入口。
// 业务逻辑不写在这里——HTTP handler 只做参数校验、调用 Caller/Service、
// 把错误映射为状态码。
package httpapi

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"

	"gbserver/services/template/internal/natsclient"
	"gbserver/services/template/internal/protocol"
)

// maxBodyBytes 限制请求体大小，防止大包拖垮内存（默认 1 MiB）。
const maxBodyBytes = 1 << 20

// Caller 是 HTTP 层依赖的 NATS 能力子集，便于单测注入假实现。
type Caller interface {
	Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error)
	PublishEvent(subject string, msgType uint32, body []byte) error
	Ready() error
	Status() string
}

// Server 组装 HTTP 路由与中间件。
type Server struct {
	log         *slog.Logger
	serviceName string
	caller      Caller
}

// New 构造 HTTP 入口；返回的 http.Handler 可直接交给 http.Server。
func New(log *slog.Logger, serviceName string, caller Caller) http.Handler {
	s := &Server{
		log:         log.With("component", "http"),
		serviceName: serviceName,
		caller:      caller,
	}

	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", s.handleHealthz)
	mux.HandleFunc("GET /readyz", s.handleReadyz)
	mux.HandleFunc("POST /api/v1/echo", s.handleEcho)
	mux.HandleFunc("POST /api/v1/events/demo", s.handlePublishDemo)
	mux.HandleFunc("POST /api/v1/webhook/{channel}", s.handleWebhook)

	// 中间件由外到内：request_id → 访问日志 → panic 恢复 → 路由。
	var h http.Handler = mux
	h = withRecovery(s.log, h)
	h = withAccessLog(s.log, h)
	h = withRequestID(h)
	return h
}

type response struct {
	Code int    `json:"code"`
	Msg  string `json:"msg"`
	Data any    `json:"data,omitempty"`
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func writeError(w http.ResponseWriter, status int, msg string) {
	writeJSON(w, status, response{Code: status, Msg: msg})
}

// handleHealthz 存活探针：进程能处理请求即返回 200，不检查下游依赖。
func (s *Server) handleHealthz(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, response{
		Code: 0,
		Msg:  "ok",
		Data: map[string]any{"service": s.serviceName},
	})
}

// handleReadyz 就绪探针：NATS 处于 CONNECTED 才返回 200，否则 503。
func (s *Server) handleReadyz(w http.ResponseWriter, r *http.Request) {
	if err := s.caller.Ready(); err != nil {
		writeJSON(w, http.StatusServiceUnavailable, response{
			Code: http.StatusServiceUnavailable,
			Msg:  "not ready",
			Data: map[string]any{"nats": s.caller.Status()},
		})
		return
	}
	writeJSON(w, http.StatusOK, response{
		Code: 0,
		Msg:  "ready",
		Data: map[string]any{"nats": s.caller.Status()},
	})
}

// handleEcho 演示 HTTP → NATS Request → Go 订阅端 → 返回 的完整内部链路。
// 真实接口应替换为按业务契约调用的 Caller，例如下单/查单。
func (s *Server) handleEcho(w http.ResponseWriter, r *http.Request) {
	body, ok := readBody(w, r)
	if !ok {
		return
	}
	if len(body) == 0 {
		writeError(w, http.StatusBadRequest, "body 不能为空")
		return
	}

	_, resp, err := s.caller.Call(r.Context(), protocol.SubjectCmdEcho, 0, body)
	if err != nil {
		s.writeCallError(w, r, "echo", err)
		return
	}
	writeRaw(w, http.StatusOK, resp)
}

// handlePublishDemo 演示 HTTP 触发一条发往 C++ 的异步事件（fire-and-forget）。
func (s *Server) handlePublishDemo(w http.ResponseWriter, r *http.Request) {
	body, ok := readBody(w, r)
	if !ok {
		return
	}
	if err := s.caller.PublishEvent(protocol.SubjectEvtDemo, 0, body); err != nil {
		s.writeCallError(w, r, "publish demo event", err)
		return
	}
	writeJSON(w, http.StatusAccepted, response{Code: 0, Msg: "accepted"})
}

// handleWebhook 是第三方回调（如支付渠道 notify）的模板入口：
// 已做 body 大小限制与 channel 路径参数提取。接入真实渠道时必须补：
//  1. 验签（用渠道密钥校验签名头，失败返回 4xx，不要泄露细节）
//  2. 幂等（按渠道流水号落库唯一键，重复回调直接返回成功）
//  3. 先落库再异步发 NATS 事件，避免回调处理超时被渠道重试
//
// 当前模板仅记录日志并返回成功，不能直接用于生产。
func (s *Server) handleWebhook(w http.ResponseWriter, r *http.Request) {
	channel := r.PathValue("channel")
	if channel == "" {
		writeError(w, http.StatusBadRequest, "缺少 channel")
		return
	}
	body, ok := readBody(w, r)
	if !ok {
		return
	}
	s.log.Info("收到 webhook（模板：未验签、未落库，仅记录）",
		"channel", channel,
		"bytes", len(body),
		"request_id", requestIDFrom(r.Context()),
	)
	writeJSON(w, http.StatusOK, response{Code: 0, Msg: "ok"})
}

// readBody 读取受限长度的请求体；过大时写 413 并返回 false。
func readBody(w http.ResponseWriter, r *http.Request) ([]byte, bool) {
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxBodyBytes))
	if err != nil {
		var maxErr *http.MaxBytesError
		if errors.As(err, &maxErr) {
			writeError(w, http.StatusRequestEntityTooLarge, "请求体超过 1MiB 上限")
			return nil, false
		}
		writeError(w, http.StatusBadRequest, "读取请求体失败")
		return nil, false
	}
	return body, true
}

// writeCallError 将 NATS 调用错误映射为 HTTP 状态码：
// 超时 → 504，无响应者/未连接 → 503，其他 → 502。
func (s *Server) writeCallError(w http.ResponseWriter, r *http.Request, op string, err error) {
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
	s.log.Warn("下游调用失败",
		"op", op, "status", status, "err", err, "request_id", requestIDFrom(r.Context()),
	)
	writeError(w, status, msg)
}

// writeRaw 返回下游原始字节：合法 JSON 按 JSON 返回，否则按二进制流返回。
func writeRaw(w http.ResponseWriter, status int, body []byte) {
	if json.Valid(body) {
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
	} else {
		w.Header().Set("Content-Type", "application/octet-stream")
	}
	w.WriteHeader(status)
	_, _ = w.Write(body)
}
