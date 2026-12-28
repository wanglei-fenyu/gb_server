package chat

import (
	"context"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"gbserver/go_services/internal/common/protocol"
)

func newModule() *Module {
	return &Module{log: slog.New(slog.NewTextHandler(io.Discard, nil))}
}

func TestNewAndName(t *testing.T) {
	m := New()
	if m == nil || m.Name() != "chat" {
		t.Fatalf("New()/Name() = %v / %q", m, m.Name())
	}
	if SubjectEvtMessage != "gb.chat.evt.message" {
		t.Errorf("SubjectEvtMessage = %q", SubjectEvtMessage)
	}
}

func TestHandleMessage(t *testing.T) {
	m := newModule()
	if _, err := m.handleMessage(context.Background(), protocol.Meta{}, nil); err != errEmptyBody {
		t.Errorf("空 body 错误 = %v, want errEmptyBody", err)
	}
	resp, err := m.handleMessage(context.Background(), protocol.Meta{}, []byte("hello"))
	if err != nil {
		t.Fatalf("handleMessage: %v", err)
	}
	if !strings.Contains(string(resp), `"accepted_bytes":5`) {
		t.Errorf("resp = %s", resp)
	}
	if !strings.Contains(string(resp), `"code":0`) {
		t.Errorf("resp 缺少 code: %s", resp)
	}
}

func TestHandleHTTPMessageRejectsEmptyBody(t *testing.T) {
	m := newModule()
	rec := httptest.NewRecorder()
	m.handleHTTPMessage(rec, httptest.NewRequest(http.MethodPost, "/api/v1/chat/message", strings.NewReader("")))
	if rec.Code != http.StatusBadRequest {
		t.Errorf("status = %d, want 400", rec.Code)
	}
}
