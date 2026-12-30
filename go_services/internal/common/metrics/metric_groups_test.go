package metrics

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/prometheus/client_golang/prometheus"
)

// 分组可以脱离门面单独构造：只注册自己负责的指标域。
func TestGroupConstructedAlone(t *testing.T) {
	reg := prometheus.NewRegistry()
	h := NewHTTPMetrics(reg)
	h.IncInFlight()
	h.ObserveHTTP("GET", "/healthz", 200, 0.01)

	families, err := reg.Gather()
	if err != nil {
		t.Fatalf("gather: %v", err)
	}
	if len(families) != 3 {
		t.Fatalf("HTTP 分组应只注册 3 个指标族, got %d", len(families))
	}
	names := make(map[string]bool)
	for _, f := range families {
		names[f.GetName()] = true
	}
	for _, want := range []string{
		"gb_go_http_requests_total", "gb_go_http_request_duration_seconds", "gb_go_http_requests_in_flight",
	} {
		if !names[want] {
			t.Errorf("缺少 %s", want)
		}
	}
}

// 门面暴露分组实例，且通过分组写入与通过门面转发写入效果一致。
func TestFacadeExposesGroups(t *testing.T) {
	r := New("mail", 6, 1, "v1.2.3")
	if r.HTTP() == nil || r.Nats() == nil || r.Etcd() == nil || r.Build() == nil {
		t.Fatal("门面应聚合 4 个分组实例")
	}

	r.HTTP().ObserveHTTP("GET", "/healthz", 200, 0.01)
	r.Nats().SetNatsConnected(1)
	r.Etcd().ObserveEtcdOperation("get", "ok")
	r.IncNatsPublished() // 兼容转发路径

	req := httptest.NewRequest(http.MethodGet, "/metrics", nil)
	req.Header.Set("Authorization", "Bearer test-token")
	rec := httptest.NewRecorder()
	r.Handler("test-token").ServeHTTP(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("/metrics status = %d", rec.Code)
	}
	body := rec.Body.String()
	for _, want := range []string{
		`gb_go_http_requests_total{code="200",method="GET",route="/healthz"} 1`,
		`gb_go_nats_connected 1`,
		`gb_go_etcd_operations_total{op="get",result="ok"} 1`,
		`gb_go_nats_messages_published_total 1`,
		`gb_go_build_info{app_type="6",instance="1",service="mail",version="v1.2.3"} 1`,
	} {
		if !strings.Contains(body, want) {
			t.Errorf("/metrics 缺少序列 %s", want)
		}
	}
}

// 各分组 HELP 文本随指标一起注册，避免以后拆分时漏登记。
func TestGroupHelpText(t *testing.T) {
	reg := prometheus.NewRegistry()
	NewBuildMetrics(reg, "login", 5, 1, "", time.Now())
	families, err := reg.Gather()
	if err != nil {
		t.Fatalf("gather: %v", err)
	}
	for _, f := range families {
		if f.GetHelp() == "" {
			t.Errorf("%s 缺少 HELP", f.GetName())
		}
	}
}
