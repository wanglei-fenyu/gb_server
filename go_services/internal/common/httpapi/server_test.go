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

	"gbserver/go_services/internal/common/natsclient"
	"gbserver/go_services/internal/common/protocol"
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

func newTestServer(c Caller) *Server {
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	return New(log, "mail", c)
}

func TestHealthz(t *testing.T) {
	h := newTestServer(&fakeCaller{}).Handler()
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
	h := newTestServer(&fakeCaller{}).Handler()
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
		h := newTestServer(&fakeCaller{}).Handler()
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/readyz", nil))
		if rec.Code != http.StatusOK {
			t.Fatalf("status = %d, want 200", rec.Code)
		}
	})
	t.Run("not ready", func(t *testing.T) {
		h := newTestServer(&fakeCaller{ready: errors.New("down"), status: "RECONNECTING"}).Handler()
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

func TestModuleRouteRegistration(t *testing.T) {
	srv := newTestServer(&fakeCaller{})
	srv.Mux().HandleFunc("GET /api/v1/ping", func(w http.ResponseWriter, r *http.Request) {
		WriteJSON(w, http.StatusOK, response{Code: 0, Msg: "pong"})
	})
	rec := httptest.NewRecorder()
	srv.Handler().ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/api/v1/ping", nil))
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), "pong") {
		t.Fatalf("status=%d body=%s", rec.Code, rec.Body.String())
	}
}

func TestReadBodyLimits(t *testing.T) {
	srv := newTestServer(&fakeCaller{})
	srv.Mux().HandleFunc("POST /echo", func(w http.ResponseWriter, r *http.Request) {
		body, ok := ReadBody(w, r)
		if !ok {
			return
		}
		WriteRaw(w, http.StatusOK, body)
	})
	big := bytes.Repeat([]byte("a"), MaxBodyBytes+1)
	rec := httptest.NewRecorder()
	srv.Handler().ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/echo", bytes.NewReader(big)))
	if rec.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("status = %d, want 413", rec.Code)
	}
}

func TestWriteCallErrorMapping(t *testing.T) {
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
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			rec := httptest.NewRecorder()
			WriteCallError(log, rec, httptest.NewRequest(http.MethodPost, "/x", nil), "x", tc.err)
			if rec.Code != tc.want {
				t.Fatalf("status = %d, want %d", rec.Code, tc.want)
			}
		})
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
