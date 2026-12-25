package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"gbserver/services/template/internal/natsclient"
	"gbserver/services/template/internal/protocol"
)

type fakeCaller struct {
	callFn func(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error)
	pubFn  func(subject string, msgType uint32, body []byte) error
	ready  error
	status string
}

func (f *fakeCaller) Call(ctx context.Context, subject string, msgType uint32, body []byte) (protocol.Meta, []byte, error) {
	if f.callFn != nil {
		return f.callFn(ctx, subject, msgType, body)
	}
	return protocol.Meta{Mode: protocol.ModeResponse}, body, nil
}

func (f *fakeCaller) PublishEvent(subject string, msgType uint32, body []byte) error {
	if f.pubFn != nil {
		return f.pubFn(subject, msgType, body)
	}
	return nil
}

func (f *fakeCaller) Ready() error { return f.ready }

func (f *fakeCaller) Status() string {
	if f.status == "" {
		return "CONNECTED"
	}
	return f.status
}

func newTestHandler(c Caller) http.Handler {
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	return New(log, "template", c)
}

func TestHealthz(t *testing.T) {
	h := newTestHandler(&fakeCaller{})
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", rec.Code)
	}
	if rec.Header().Get("X-Request-ID") == "" {
		t.Error("缺少 X-Request-ID 响应头")
	}
	var body response
	if err := json.Unmarshal(rec.Body.Bytes(), &body); err != nil {
		t.Fatalf("decode: %v", err)
	}
	if body.Code != 0 || body.Msg != "ok" {
		t.Errorf("body = %+v", body)
	}
}

func TestRequestIDPassthrough(t *testing.T) {
	h := newTestHandler(&fakeCaller{})
	req := httptest.NewRequest(http.MethodGet, "/healthz", nil)
	req.Header.Set("X-Request-ID", "trace-123")
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if got := rec.Header().Get("X-Request-ID"); got != "trace-123" {
		t.Errorf("X-Request-ID = %q, want trace-123", got)
	}
}

func TestReadyz(t *testing.T) {
	t.Run("ready", func(t *testing.T) {
		h := newTestHandler(&fakeCaller{})
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/readyz", nil))
		if rec.Code != http.StatusOK {
			t.Fatalf("status = %d, want 200", rec.Code)
		}
	})
	t.Run("not ready", func(t *testing.T) {
		h := newTestHandler(&fakeCaller{ready: errors.New("down"), status: "RECONNECTING"})
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/readyz", nil))
		if rec.Code != http.StatusServiceUnavailable {
			t.Fatalf("status = %d, want 503", rec.Code)
		}
		if !strings.Contains(rec.Body.String(), "RECONNECTING") {
			t.Errorf("body = %q, want nats status", rec.Body.String())
		}
	})
}

func TestEchoSuccess(t *testing.T) {
	var gotSubject string
	var gotBody []byte
	fc := &fakeCaller{callFn: func(_ context.Context, subject string, _ uint32, body []byte) (protocol.Meta, []byte, error) {
		gotSubject = subject
		gotBody = append([]byte(nil), body...)
		return protocol.Meta{Mode: protocol.ModeResponse}, body, nil
	}}
	h := newTestHandler(fc)

	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/api/v1/echo", bytes.NewBufferString(`{"a":1}`))
	h.ServeHTTP(rec, req)

	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200; body=%s", rec.Code, rec.Body.String())
	}
	if gotSubject != protocol.SubjectCmdEcho {
		t.Errorf("subject = %q, want %q", gotSubject, protocol.SubjectCmdEcho)
	}
	if string(gotBody) != `{"a":1}` {
		t.Errorf("body = %q", gotBody)
	}
	if ct := rec.Header().Get("Content-Type"); !strings.HasPrefix(ct, "application/json") {
		t.Errorf("Content-Type = %q, want application/json", ct)
	}
	if rec.Body.String() != `{"a":1}` {
		t.Errorf("resp = %q", rec.Body.String())
	}
}

func TestEchoBinaryResponse(t *testing.T) {
	fc := &fakeCaller{callFn: func(_ context.Context, _ string, _ uint32, _ []byte) (protocol.Meta, []byte, error) {
		return protocol.Meta{Mode: protocol.ModeResponse}, []byte{0x00, 0x01, 0xFF}, nil
	}}
	h := newTestHandler(fc)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/echo", bytes.NewBufferString("x")))
	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", rec.Code)
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/octet-stream" {
		t.Errorf("Content-Type = %q, want application/octet-stream", ct)
	}
}

func TestEchoEmptyBody(t *testing.T) {
	called := false
	fc := &fakeCaller{callFn: func(context.Context, string, uint32, []byte) (protocol.Meta, []byte, error) {
		called = true
		return protocol.Meta{}, nil, nil
	}}
	h := newTestHandler(fc)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/echo", nil))
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("status = %d, want 400", rec.Code)
	}
	if called {
		t.Error("空 body 不应调用下游")
	}
}

func TestEchoBodyTooLarge(t *testing.T) {
	h := newTestHandler(&fakeCaller{})
	big := bytes.Repeat([]byte("a"), maxBodyBytes+1)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/echo", bytes.NewReader(big)))
	if rec.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("status = %d, want 413", rec.Code)
	}
}

func TestEchoErrorMapping(t *testing.T) {
	cases := []struct {
		name string
		err  error
		want int
	}{
		{"timeout", natsclient.ErrTimeout, http.StatusGatewayTimeout},
		{"no responders", natsclient.ErrNoResponders, http.StatusServiceUnavailable},
		{"unavailable", natsclient.ErrUnavailable, http.StatusServiceUnavailable},
		{"other", errors.New("boom"), http.StatusBadGateway},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			fc := &fakeCaller{callFn: func(context.Context, string, uint32, []byte) (protocol.Meta, []byte, error) {
				return protocol.Meta{}, nil, tc.err
			}}
			h := newTestHandler(fc)
			rec := httptest.NewRecorder()
			h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/echo", bytes.NewBufferString("x")))
			if rec.Code != tc.want {
				t.Fatalf("status = %d, want %d; body=%s", rec.Code, tc.want, rec.Body.String())
			}
		})
	}
}

func TestPublishDemoEvent(t *testing.T) {
	var gotSubject string
	var gotBody []byte
	fc := &fakeCaller{pubFn: func(subject string, _ uint32, body []byte) error {
		gotSubject = subject
		gotBody = append([]byte(nil), body...)
		return nil
	}}
	h := newTestHandler(fc)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/events/demo", bytes.NewBufferString(`{"event":"paid"}`)))
	if rec.Code != http.StatusAccepted {
		t.Fatalf("status = %d, want 202", rec.Code)
	}
	if gotSubject != protocol.SubjectEvtDemo || string(gotBody) != `{"event":"paid"}` {
		t.Errorf("subject=%q body=%q", gotSubject, gotBody)
	}
}

func TestPublishDemoError(t *testing.T) {
	fc := &fakeCaller{pubFn: func(string, uint32, []byte) error { return natsclient.ErrUnavailable }}
	h := newTestHandler(fc)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/events/demo", bytes.NewBufferString("x")))
	if rec.Code != http.StatusServiceUnavailable {
		t.Fatalf("status = %d, want 503", rec.Code)
	}
}

func TestWebhook(t *testing.T) {
	h := newTestHandler(&fakeCaller{})
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/v1/webhook/wxpay", bytes.NewBufferString(`{"out_trade_no":"1"}`)))
	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", rec.Code)
	}
}

func TestMethodNotAllowed(t *testing.T) {
	h := newTestHandler(&fakeCaller{})
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/api/v1/echo", nil))
	if rec.Code != http.StatusMethodNotAllowed {
		t.Fatalf("status = %d, want 405", rec.Code)
	}
}

func TestRecoveryMiddleware(t *testing.T) {
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	h := withRequestID(withRecovery(log, http.HandlerFunc(func(http.ResponseWriter, *http.Request) {
		panic("boom")
	})))
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/panic", nil))
	if rec.Code != http.StatusInternalServerError {
		t.Fatalf("status = %d, want 500", rec.Code)
	}
	if !strings.Contains(rec.Body.String(), "internal server error") {
		t.Errorf("body = %q", rec.Body.String())
	}
}
