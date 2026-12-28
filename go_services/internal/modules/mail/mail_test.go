package mail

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
	if m == nil || m.Name() != "mail" {
		t.Fatalf("New()/Name() = %v / %q", m, m.Name())
	}
	if SubjectEvtSent != "gb.mail.evt.sent" {
		t.Errorf("SubjectEvtSent = %q", SubjectEvtSent)
	}
}

func TestHandleSend(t *testing.T) {
	m := newModule()
	if _, err := m.handleSend(context.Background(), protocol.Meta{}, nil); err != errEmptyBody {
		t.Errorf("空 body 错误 = %v, want errEmptyBody", err)
	}
	resp, err := m.handleSend(context.Background(), protocol.Meta{}, []byte("abcdefgh"))
	if err != nil {
		t.Fatalf("handleSend: %v", err)
	}
	if !strings.Contains(string(resp), `"accepted_bytes":8`) {
		t.Errorf("resp = %s", resp)
	}
}

func TestHandleHTTPSendRejectsEmptyBody(t *testing.T) {
	m := newModule()
	rec := httptest.NewRecorder()
	m.handleHTTPSend(rec, httptest.NewRequest(http.MethodPost, "/api/v1/mail/send", strings.NewReader("")))
	if rec.Code != http.StatusBadRequest {
		t.Errorf("status = %d, want 400", rec.Code)
	}
}

func TestHandleWebhook(t *testing.T) {
	m := newModule()
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/v1/webhook/smtp", strings.NewReader("{}"))
	req.SetPathValue("channel", "smtp")
	m.handleWebhook(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", rec.Code)
	}
	if !strings.Contains(rec.Body.String(), `"code":0`) {
		t.Errorf("body = %s", rec.Body.String())
	}

	rec = httptest.NewRecorder()
	req = httptest.NewRequest(http.MethodPost, "/api/v1/webhook/", nil)
	m.handleWebhook(rec, req)
	if rec.Code != http.StatusBadRequest {
		t.Errorf("缺 channel 时 status = %d, want 400", rec.Code)
	}
}
