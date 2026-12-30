// Package metrics 提供 Go 服务的 Prometheus 指标注册表与 /metrics Handler。
//
// 命名约定：Go 侧指标统一 gb_go_* 前缀，与 C++ 侧 gb_*（gb_connections_total、
// gb_auth_*、gb_nats_* 等）区分但风格一致，便于同一套 Prometheus/Grafana 同时抓两边。
// 端点 /metrics 与 C++ admin 面一样要求 Bearer token（config.yml 的 admin.token，非空且 ≥16 字符）；
// token 为空时 Handler 一律返回 401（fail-closed）。
//
// 分层（对齐 C++ common/observability/ 的指标分组模式）：
//
//	业务代码 ──► 分组小类（metric_*.go，每个类独占指标名与 HELP）
//	                │
//	                ▼
//	          Registry 门面（本文件，聚合分组 + /metrics Handler）
//
// 基础设施分组通过门面单例使用（New 一次），也可以按需 NewXxxMetrics 单独构造实例。
package metrics

import (
	"crypto/subtle"
	"net/http"
	"time"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promhttp"
)

// Registry 是 Go 服务指标门面：持有独立 Registry（不混入 Go runtime / process
// 默认采集器，输出更可控），并按指标域聚合若干分组实例。
type Registry struct {
	reg   *prometheus.Registry
	http  *HTTPMetrics
	nats  *NatsMetrics
	etcd  *EtcdMetrics
	build *BuildMetrics
}

// New 构造门面并注册全部内置指标分组；version 写入 gb_go_build_info。
func New(service string, appType, instanceID int, version string) *Registry {
	start := time.Now()
	reg := prometheus.NewRegistry()
	return &Registry{
		reg:   reg,
		http:  NewHTTPMetrics(reg),
		nats:  NewNatsMetrics(reg),
		etcd:  NewEtcdMetrics(reg),
		build: NewBuildMetrics(reg, service, appType, instanceID, version, start),
	}
}

// HTTP / Nats / Etcd / Build 暴露分组实例：只需要某一类指标时可单独传递对应实例，
// 不必把整个门面注进去（与 C++ Metrics::Instance().Messages() 用法一致）。
func (r *Registry) HTTP() *HTTPMetrics   { return r.http }
func (r *Registry) Nats() *NatsMetrics   { return r.nats }
func (r *Registry) Etcd() *EtcdMetrics   { return r.etcd }
func (r *Registry) Build() *BuildMetrics { return r.build }

// Handler 返回 /metrics 的 http.Handler；token 必须非空，未配置时一律 401（fail-closed，
// 由 config.Validate 在启动阶段先行拦截空 token）。
func (r *Registry) Handler(token string) http.Handler {
	h := promhttp.HandlerFor(r.reg, promhttp.HandlerOpts{})
	if token == "" {
		return http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
			w.Header().Set("WWW-Authenticate", "Bearer")
			http.Error(w, "unauthorized", http.StatusUnauthorized)
		})
	}
	want := "Bearer " + token
	return http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		got := req.Header.Get("Authorization")
		if len(got) != len(want) || subtle.ConstantTimeCompare([]byte(got), []byte(want)) != 1 {
			w.Header().Set("WWW-Authenticate", "Bearer")
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		h.ServeHTTP(w, req)
	})
}

// ── 接口兼容转发 ────────────────────────────────────────────────────────
// 门面继续实现 httpapi.HTTPRecorder / natsclient.Metrics / etcdclient.Metrics，
// 老调用方无需改动；新代码建议直接持有对应分组实例。

func (r *Registry) IncInFlight() { r.http.IncInFlight() }
func (r *Registry) DecInFlight() { r.http.DecInFlight() }
func (r *Registry) ObserveHTTP(method, route string, code int, seconds float64) {
	r.http.ObserveHTTP(method, route, code, seconds)
}

func (r *Registry) IncNatsPublished() { r.nats.IncNatsPublished() }
func (r *Registry) ObserveNatsCall(seconds float64, result string) {
	r.nats.ObserveNatsCall(seconds, result)
}
func (r *Registry) SetNatsConnected(v float64) { r.nats.SetNatsConnected(v) }

func (r *Registry) SetEtcdConnected(v float64) { r.etcd.SetEtcdConnected(v) }
func (r *Registry) IncEtcdConnectFailures()    { r.etcd.IncEtcdConnectFailures() }
func (r *Registry) ObserveEtcdOperation(op, result string) {
	r.etcd.ObserveEtcdOperation(op, result)
}
