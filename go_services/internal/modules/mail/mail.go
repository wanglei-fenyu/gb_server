// Package mail 是邮件服务模块（APP_MAIL=6）。
// 负责邮件发送命令、发送结果事件与渠道回调入口；公共启动流程由 common/lifecycle 负责。
package mail

import (
	"context"
	"errors"
	"log/slog"
	"net/http"
	"strconv"

	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
	"gbserver/go_services/internal/common/msgids"
	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
)

// NATS subject 命名约定：gb.<svc>.cmd.<action> / gb.<svc>.evt.<event>。
// 命令主题统一从 msgids 取，避免多处硬编码漂移。
const (
	SubjectEvtSent = "gb.mail.evt.sent"
)

var errEmptyBody = errors.New("mail: body 不能为空")

// Module 实现邮件服务的业务装配。
type Module struct {
	log  *slog.Logger
	nats *natsclient.Client
}

// New 返回模块工厂，供 cmd/mail/main.go 传给 lifecycle.Run。
func New() module.Module { return &Module{} }

func (m *Module) Name() string { return "mail" }

func (m *Module) Init(deps module.Deps) error {
	m.log = deps.Log.With("component", "mail")
	m.nats = deps.Nats

	// 同一服务的多实例共享队列组，由 NATS 做负载均衡；
	// 主题内再按 meta.Type 分发，以后加邮件消息不用新开主题。
	d := deps.Nats.NewDispatcher()
	if err := d.Register(msgids.TypeMailSend, m.handleSend); err != nil {
		return err
	}
	if _, err := deps.Nats.HandleDispatcher(msgids.SubjectMailSend, deps.Config.NatsQueueGroup, d); err != nil {
		return err
	}
	// 定向通道 gb.mail.cmd.send.<本实例号>：queue 传空串，只有本进程收到，
	// 与任意层是不重叠的地址空间，沿用同一个 dispatcher 按 meta.Type 分发。
	if directed := msgids.InstanceSubject("mail", "cmd.send", deps.Config.ServiceID); directed != "" {
		if _, err := deps.Nats.HandleDispatcher(directed, "", d); err != nil {
			return err
		}
	}

	mux := deps.HTTP.Mux()
	mux.HandleFunc("POST /api/v1/mail/send", m.handleHTTPSend)
	mux.HandleFunc("POST /api/v1/webhook/{channel}", m.handleWebhook)
	return nil
}

// handleSend 处理 C++ / HTTP 发来的同步发送命令。
// 接入真实邮件渠道时在这里做模板渲染、SMTP/渠道调用、幂等与失败重试；
// 业务结果编码进响应 body，不要依赖 natsclient 的 500 兜底。
func (m *Module) handleSend(_ context.Context, _ protocol.Meta, body []byte) ([]byte, error) {
	if len(body) == 0 {
		return nil, errEmptyBody
	}
	m.log.Info("处理邮件发送命令（骨架：未接真实渠道）", "bytes", len(body))
	return []byte(`{"code":0,"msg":"ok","data":{"accepted_bytes":` + strconv.Itoa(len(body)) + `}}`), nil
}

func (m *Module) handleHTTPSend(w http.ResponseWriter, r *http.Request) {
	body, ok := httpapi.ReadBody(w, r)
	if !ok {
		return
	}
	if len(body) == 0 {
		httpapi.WriteError(w, http.StatusBadRequest, "body 不能为空")
		return
	}
	_, resp, err := m.nats.Call(r.Context(), msgids.SubjectMailSend, msgids.TypeMailSend, body)
	if err != nil {
		httpapi.WriteCallError(m.log, w, r, "mail.send", err)
		return
	}
	httpapi.WriteRaw(w, http.StatusOK, resp)
}

// handleWebhook 是渠道回调模板入口；接入真实渠道前必须补验签、幂等与先落库后发事件。
func (m *Module) handleWebhook(w http.ResponseWriter, r *http.Request) {
	channel := r.PathValue("channel")
	if channel == "" {
		httpapi.WriteError(w, http.StatusBadRequest, "缺少 channel")
		return
	}
	body, ok := httpapi.ReadBody(w, r)
	if !ok {
		return
	}
	m.log.Info("收到渠道回调（骨架：未验签未落库）", "channel", channel, "bytes", len(body))
	httpapi.WriteJSON(w, http.StatusOK, map[string]any{"code": 0, "msg": "ok"})
}
