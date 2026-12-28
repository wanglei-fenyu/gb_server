// Package chat 是聊天服务模块（APP_CHAT=7）。
// 负责聊天消息命令与消息事件；公共启动流程由 common/lifecycle 负责。
package chat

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
	SubjectEvtMessage = "gb.chat.evt.message"
)

var errEmptyBody = errors.New("chat: body 不能为空")

// Module 实现聊天服务的业务装配。
type Module struct {
	log  *slog.Logger
	nats *natsclient.Client
}

// New 返回模块工厂，供 cmd/chat/main.go 传给 lifecycle.Run。
func New() module.Module { return &Module{} }

func (m *Module) Name() string { return "chat" }

func (m *Module) Init(deps module.Deps) error {
	m.log = deps.Log.With("component", "chat")
	m.nats = deps.Nats

	// 命令主题只挂一个分发入口，具体回调由 meta.Type 决定；
	// 以后加聊天消息只需再 Register 一个编号，不用新开主题或订阅。
	d := deps.Nats.NewDispatcher()
	if err := d.Register(msgids.TypeChatMessage, m.handleMessage); err != nil {
		return err
	}
	if _, err := deps.Nats.HandleDispatcher(msgids.SubjectChatMessage, deps.Config.NatsQueueGroup, d); err != nil {
		return err
	}
	// 定向通道 gb.chat.cmd.message.<本实例号>：queue 传空串，只有本进程收到，
	// 与任意层是不重叠的地址空间，沿用同一个 dispatcher 按 meta.Type 分发。
	if directed := msgids.InstanceSubject("chat", "cmd.message", deps.Config.ServiceID); directed != "" {
		if _, err := deps.Nats.HandleDispatcher(directed, "", d); err != nil {
			return err
		}
	}

	deps.HTTP.Mux().HandleFunc("POST /api/v1/chat/message", m.handleHTTPMessage)
	return nil
}

// handleMessage 处理 C++ / HTTP 发来的聊天消息命令（骨架）。
func (m *Module) handleMessage(_ context.Context, _ protocol.Meta, body []byte) ([]byte, error) {
	if len(body) == 0 {
		return nil, errEmptyBody
	}
	m.log.Info("处理聊天消息命令（骨架）", "bytes", len(body))
	return []byte(`{"code":0,"msg":"ok","data":{"accepted_bytes":` + strconv.Itoa(len(body)) + `}}`), nil
}

func (m *Module) handleHTTPMessage(w http.ResponseWriter, r *http.Request) {
	body, ok := httpapi.ReadBody(w, r)
	if !ok {
		return
	}
	if len(body) == 0 {
		httpapi.WriteError(w, http.StatusBadRequest, "body 不能为空")
		return
	}
	_, resp, err := m.nats.Call(r.Context(), msgids.SubjectChatMessage, msgids.TypeChatMessage, body)
	if err != nil {
		httpapi.WriteCallError(m.log, w, r, "chat.message", err)
		return
	}
	httpapi.WriteRaw(w, http.StatusOK, resp)
}
