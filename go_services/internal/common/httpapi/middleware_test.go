package httpapi

import (
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestStatusRecorderTracksStatusAndBytes(t *testing.T) {
	rec := httptest.NewRecorder()
	sr := &statusRecorder{ResponseWriter: rec}

	sr.Write([]byte("abc"))
	if sr.status != http.StatusOK || sr.bytes != 3 {
		t.Errorf("隐式 200: status=%d bytes=%d", sr.status, sr.bytes)
	}
	sr.Write([]byte("de"))
	if sr.bytes != 5 {
		t.Errorf("bytes = %d, want 5", sr.bytes)
	}

	rec2 := httptest.NewRecorder()
	sr2 := &statusRecorder{ResponseWriter: rec2}
	sr2.WriteHeader(http.StatusCreated)
	sr2.Write([]byte("x"))
	if sr2.status != http.StatusCreated || sr2.bytes != 1 || rec2.Code != http.StatusCreated {
		t.Errorf("显式状态: status=%d bytes=%d code=%d", sr2.status, sr2.bytes, rec2.Code)
	}
}

func TestWithRequestIDGeneratesAndClamps(t *testing.T) {
	h := withRequestID(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if id := requestIDFrom(r.Context()); id != "" {
			w.Header().Set("X-Seen", id)
		}
	}))

	// 未提供时生成 16 位 hex
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/", nil))
	id := rec.Header().Get("X-Request-ID")
	if len(id) != 16 || rec.Header().Get("X-Seen") != id {
		t.Errorf("生成 request_id = %q, seen = %q", id, rec.Header().Get("X-Seen"))
	}

	// 超长 id 被替换
	long := strings.Repeat("a", 65)
	req := httptest.NewRequest(http.MethodGet, "/", nil)
	req.Header.Set("X-Request-ID", long)
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if got := rec.Header().Get("X-Request-ID"); got == long || len(got) != 16 {
		t.Errorf("超长 id 未被替换: %q", got)
	}

	// 合法 id 原样透传
	req = httptest.NewRequest(http.MethodGet, "/", nil)
	req.Header.Set("X-Request-ID", "trace-abc")
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if got := rec.Header().Get("X-Request-ID"); got != "trace-abc" {
		t.Errorf("透传 id = %q", got)
	}
}

func TestRequestIDFromEmptyContext(t *testing.T) {
	if got := requestIDFrom(httptest.NewRequest(http.MethodGet, "/", nil).Context()); got != "" {
		t.Errorf("无上下文时 = %q, want 空串", got)
	}
}

func TestAllDigits(t *testing.T) {
	for _, s := range []string{"0", "123", "0001"} {
		if !allDigits(s) {
			t.Errorf("allDigits(%q) = false", s)
		}
	}
	for _, s := range []string{"", "12a", " 1", "1.0", "-1"} {
		if allDigits(s) {
			t.Errorf("allDigits(%q) = true", s)
		}
	}
}

func TestRouteOfUsesMuxPattern(t *testing.T) {
	req := httptest.NewRequest(http.MethodGet, "/healthz", nil)
	req.Pattern = "GET /healthz"
	if got := routeOf(req); got != "/healthz" {
		t.Errorf("routeOf(pattern) = %q", got)
	}
	req.Pattern = "/plain"
	if got := routeOf(req); got != "/plain" {
		t.Errorf("routeOf(no method) = %q", got)
	}
}

func TestWithAccessLogCountsAndLogs(t *testing.T) {
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	var gotStatus int
	h := withAccessLog(log, nil, http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusTeapot)
		gotStatus = http.StatusTeapot
	}))
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/x", nil))
	if gotStatus != http.StatusTeapot || rec.Code != http.StatusTeapot {
		t.Errorf("status = %d / %d", gotStatus, rec.Code)
	}
}
