package httpapi

import (
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

type fakeLevel struct {
	level string
	err   error
}

func (f *fakeLevel) Level() string { return f.level }
func (f *fakeLevel) SetLevel(s string) error {
	if f.err != nil {
		return f.err
	}
	f.level = strings.ToLower(s)
	return nil
}

type fakeRecorder struct {
	inFlight int
	maxSeen  int
	calls    []string
}

func (r *fakeRecorder) IncInFlight() {
	r.inFlight++
	if r.inFlight > r.maxSeen {
		r.maxSeen = r.inFlight
	}
}
func (r *fakeRecorder) DecInFlight() { r.inFlight-- }
func (r *fakeRecorder) ObserveHTTP(method, route string, code int, seconds float64) {
	r.calls = append(r.calls, method+" "+route)
}

func TestAdminLogLevel(t *testing.T) {
	srv := newTestServer(&fakeCaller{})
	ctl := &fakeLevel{level: "info"}
	srv.Configure(nil, ctl, "tok")
	h := srv.Handler()

	do := func(method, path, body, token string) *httptest.ResponseRecorder {
		req := httptest.NewRequest(method, path, strings.NewReader(body))
		if token != "" {
			req.Header.Set("Authorization", token)
		}
		rec := httptest.NewRecorder()
		h.ServeHTTP(rec, req)
		return rec
	}

	if rec := do(http.MethodGet, "/admin/log/level", "", ""); rec.Code != http.StatusUnauthorized {
		t.Errorf("无 token GET = %d, want 401", rec.Code)
	}
	rec := do(http.MethodGet, "/admin/log/level", "", "Bearer tok")
	if rec.Code != http.StatusOK {
		t.Fatalf("GET = %d, want 200", rec.Code)
	}
	var resp struct {
		Data struct {
			Level string `json:"level"`
		} `json:"data"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil || resp.Data.Level != "info" {
		t.Fatalf("GET 响应异常: %s (%v)", rec.Body.String(), err)
	}

	if rec := do(http.MethodPost, "/admin/log/level?level=DEBUG", "", "Bearer tok"); rec.Code != http.StatusOK {
		t.Fatalf("query 改级别 = %d: %s", rec.Code, rec.Body.String())
	}
	if ctl.Level() != "debug" {
		t.Errorf("ctl.Level() = %q, want debug", ctl.Level())
	}
	if rec := do(http.MethodPost, "/admin/log/level", `{"level":"error"}`, "Bearer tok"); rec.Code != http.StatusOK {
		t.Fatalf("JSON 改级别 = %d: %s", rec.Code, rec.Body.String())
	}
	if ctl.Level() != "error" {
		t.Errorf("ctl.Level() = %q, want error", ctl.Level())
	}
	ctl.err = errors.New("非法日志级别")
	if rec := do(http.MethodPost, "/admin/log/level", `{"level":"verbose"}`, "Bearer tok"); rec.Code != http.StatusBadRequest {
		t.Errorf("非法级别 = %d, want 400", rec.Code)
	}
	if rec := do(http.MethodPost, "/admin/log/level", "", "Bearer tok"); rec.Code != http.StatusBadRequest {
		t.Errorf("缺 level = %d, want 400", rec.Code)
	}
}

// 未配置 admin token 时 admin 面必须 fail-closed（不再静默免鉴权）。
func TestAdminRejectsWhenTokenEmpty(t *testing.T) {
	srv := newTestServer(&fakeCaller{})
	ctl := &fakeLevel{level: "info"}
	srv.Configure(nil, ctl, "")
	h := srv.Handler()

	req := httptest.NewRequest(http.MethodGet, "/admin/log/level", nil)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("空 adminToken GET = %d, want 401", rec.Code)
	}
	req = httptest.NewRequest(http.MethodPost, "/admin/log/level?level=debug", nil)
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	if rec.Code != http.StatusUnauthorized {
		t.Fatalf("空 adminToken POST = %d, want 401", rec.Code)
	}
	if ctl.Level() != "info" {
		t.Errorf("未鉴权请求不应修改日志级别，当前 %q", ctl.Level())
	}
}

func TestHTTPRecorderMiddleware(t *testing.T) {
	srv := newTestServer(&fakeCaller{})
	rec := &fakeRecorder{}
	srv.Configure(rec, nil, "")
	srv.Mux().HandleFunc("GET /api/v1/ping", func(w http.ResponseWriter, _ *http.Request) {
		WriteJSON(w, http.StatusOK, map[string]string{"pong": "ok"})
	})
	h := srv.Handler()

	h.ServeHTTP(httptest.NewRecorder(), httptest.NewRequest(http.MethodGet, "/api/v1/ping", nil))
	h.ServeHTTP(httptest.NewRecorder(), httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if len(rec.calls) != 2 {
		t.Fatalf("ObserveHTTP 调用 %d 次, want 2: %v", len(rec.calls), rec.calls)
	}
	if rec.inFlight != 0 || rec.maxSeen != 1 {
		t.Errorf("in-flight 计数异常: now=%d max=%d", rec.inFlight, rec.maxSeen)
	}
	if rec.calls[0] != "GET /api/v1/ping" || rec.calls[1] != "GET /healthz" {
		t.Errorf("route 标签异常: %v", rec.calls)
	}
}

func TestRouteOfNormalizesHighCardinality(t *testing.T) {
	cases := map[string]string{
		"/api/v1/webhook/abcdefghijklmnopqrstuvwxyz123456": "/api/v1/webhook/{id}",
		"/api/v1/user/123456789":                           "/api/v1/user/{id}",
		"/healthz":                                         "/healthz",
	}
	for path, want := range cases {
		req := httptest.NewRequest(http.MethodGet, path, nil)
		if got := routeOf(req); got != want {
			t.Errorf("routeOf(%q) = %q, want %q", path, got, want)
		}
	}
}
