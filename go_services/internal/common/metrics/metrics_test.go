package metrics

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestRegistryExportsExpectedMetrics(t *testing.T) {
	r := New("mail", 6, 1, "v1.2.3")
	r.IncInFlight()
	r.ObserveHTTP("GET", "/healthz", 200, 0.01)
	r.ObserveHTTP("POST", "POST /api/v1/mail/send", 500, 0.2)
	r.DecInFlight()
	r.IncNatsPublished()
	r.ObserveNatsCall(0.02, "ok")
	r.SetNatsConnected(1)
	r.SetEtcdConnected(1)
	r.IncEtcdConnectFailures()
	r.ObserveEtcdOperation("get", "ok")

	req := httptest.NewRequest(http.MethodGet, "/metrics", nil)
	req.Header.Set("Authorization", "Bearer test-token")
	rec := httptest.NewRecorder()
	r.Handler("test-token").ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("/metrics status = %d", rec.Code)
	}
	body := rec.Body.String()
	for _, name := range []string{
		"gb_go_http_requests_total", "gb_go_http_request_duration_seconds",
		"gb_go_http_requests_in_flight", "gb_go_nats_messages_published_total",
		"gb_go_nats_calls_total", "gb_go_nats_call_duration_seconds", "gb_go_nats_connected",
		"gb_go_etcd_connected", "gb_go_etcd_connect_failures_total", "gb_go_etcd_operations_total",
		"gb_go_build_info", "gb_go_uptime_seconds",
	} {
		if !strings.Contains(body, name) {
			t.Errorf("/metrics 缺少 %s", name)
		}
	}
	for _, want := range []string{
		`gb_go_http_requests_total{code="200",method="GET",route="/healthz"} 1`,
		`gb_go_build_info{app_type="6",instance="1",service="mail",version="v1.2.3"} 1`,
		`gb_go_nats_calls_total{result="ok"} 1`,
		`gb_go_etcd_operations_total{op="get",result="ok"} 1`,
	} {
		if !strings.Contains(body, want) {
			t.Errorf("/metrics 缺少序列 %s", want)
		}
	}
}

func TestHandlerBearerToken(t *testing.T) {
	r := New("login", 5, 1, "dev")
	// 空 token 必须 fail-closed：任何请求都 401（不能静默放开 /metrics）
	recEmpty := httptest.NewRecorder()
	r.Handler("").ServeHTTP(recEmpty, httptest.NewRequest(http.MethodGet, "/metrics", nil))
	if recEmpty.Code != http.StatusUnauthorized {
		t.Fatalf("空 token /metrics status = %d, want 401", recEmpty.Code)
	}
	h := r.Handler("s3cret")
	for _, tc := range []struct {
		name, token string
		want        int
	}{
		{"no token", "", http.StatusUnauthorized},
		{"wrong token", "Bearer wrong", http.StatusUnauthorized},
		{"good token", "Bearer s3cret", http.StatusOK},
	} {
		t.Run(tc.name, func(t *testing.T) {
			req := httptest.NewRequest(http.MethodGet, "/metrics", nil)
			if tc.token != "" {
				req.Header.Set("Authorization", tc.token)
			}
			rec := httptest.NewRecorder()
			h.ServeHTTP(rec, req)
			if rec.Code != tc.want {
				t.Errorf("status = %d, want %d", rec.Code, tc.want)
			}
			if tc.want == http.StatusOK && !strings.Contains(rec.Body.String(), "gb_go_build_info") {
				t.Error("鉴权通过后未返回指标")
			}
		})
	}
}
