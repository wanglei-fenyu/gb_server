package login

import (
	"encoding/json"
	"io"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"gbserver/go_services/internal/common/config"
	"gbserver/go_services/internal/common/httpapi"
	"gbserver/go_services/internal/common/module"
)

func newTestModule(t *testing.T, upstream string) (*Module, http.Handler) {
	t.Helper()
	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	api := httpapi.New(log, "login", nil)
	m := &Module{
		log:    log,
		dbAddr: strings.TrimRight(upstream, "/"),
		client: &http.Client{Timeout: 2 * time.Second},
	}
	if err := m.Init(module.Deps{
		Log:    log,
		Config: config.Config{DBHTTPAddr: upstream, RequestTimeout: 2 * time.Second},
		HTTP:   api,
	}); err != nil {
		t.Fatalf("Init: %v", err)
	}
	return m, api.Handler()
}

func TestLoginForwardsCredentialsAndGateway(t *testing.T) {
	var gotPath string
	var gotBody map[string]string
	upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotPath = r.URL.Path
		_ = json.NewDecoder(r.Body).Decode(&gotBody)
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write([]byte(`{"code":0,"msg":"ok","data":{"gateway":"127.0.0.1:11400","token":"t","expires_in":86400}}`))
	}))
	defer upstream.Close()

	_, handler := newTestModule(t, upstream.URL)
	req := httptest.NewRequest(http.MethodPost, "/api/login",
		strings.NewReader(`{"username":"alice","password":"secret"}`))
	rec := httptest.NewRecorder()
	handler.ServeHTTP(rec, req)

	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, body = %s", rec.Code, rec.Body.String())
	}
	if gotPath != "/api/login" || gotBody["username"] != "alice" || gotBody["password"] != "secret" {
		t.Fatalf("upstream got path=%q body=%+v", gotPath, gotBody)
	}
	var resp struct {
		Code int `json:"code"`
		Data struct {
			Gateway string `json:"gateway"`
		} `json:"data"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
		t.Fatalf("decode response: %v", err)
	}
	if resp.Code != 0 || resp.Data.Gateway != "127.0.0.1:11400" {
		t.Fatalf("unexpected response: %s", rec.Body.String())
	}
}

func TestLoginValidation(t *testing.T) {
	cases := []struct {
		name   string
		body   string
		status int
	}{
		{"invalid json", `{`, http.StatusBadRequest},
		{"empty username", `{"username":"","password":"x"}`, http.StatusUnauthorized},
		{"empty password", `{"username":"alice","password":""}`, http.StatusUnauthorized},
		{"username too long", `{"username":"` + strings.Repeat("a", 65) + `","password":"x"}`, http.StatusUnauthorized},
		{"body too large", `{"username":"alice","password":"` + strings.Repeat("x", 9000) + `"}`, http.StatusRequestEntityTooLarge},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			called := false
			upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				called = true
			}))
			defer upstream.Close()

			_, handler := newTestModule(t, upstream.URL)
			rec := httptest.NewRecorder()
			handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login", strings.NewReader(tc.body)))
			if rec.Code != tc.status {
				t.Fatalf("status = %d, want %d, body = %s", rec.Code, tc.status, rec.Body.String())
			}
			if called {
				t.Fatal("上游不应收到非法请求")
			}
		})
	}
}

func TestLoginUpstreamStatusAndFailure(t *testing.T) {
	t.Run("401 passthrough", func(t *testing.T) {
		upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			w.WriteHeader(http.StatusUnauthorized)
			_, _ = w.Write([]byte(`{"code":1,"msg":"invalid credentials"}`))
		}))
		defer upstream.Close()
		_, handler := newTestModule(t, upstream.URL)
		rec := httptest.NewRecorder()
		handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
			strings.NewReader(`{"username":"alice","password":"wrong"}`)))
		if rec.Code != http.StatusUnauthorized || !strings.Contains(rec.Body.String(), "invalid credentials") {
			t.Fatalf("got %d %s", rec.Code, rec.Body.String())
		}
	})
	t.Run("upstream down", func(t *testing.T) {
		upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {}))
		upstream.Close()
		_, handler := newTestModule(t, upstream.URL)
		rec := httptest.NewRecorder()
		handler.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/api/login",
			strings.NewReader(`{"username":"alice","password":"secret"}`)))
		if rec.Code != http.StatusBadGateway {
			t.Fatalf("status = %d, want 502", rec.Code)
		}
	})
	t.Run("missing db addr", func(t *testing.T) {
		log := slog.New(slog.NewTextHandler(io.Discard, nil))
		api := httpapi.New(log, "login", nil)
		m := New()
		if err := m.Init(module.Deps{Log: log, HTTP: api}); err == nil {
			t.Fatal("期望缺少上游地址时报错")
		}
	})
}
