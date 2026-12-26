// Package metrics 提供 Go 服务的 Prometheus 指标注册表与 /metrics Handler。
//
// 命名约定：Go 侧指标统一 gb_go_* 前缀，与 C++ 侧 gb_*（gb_connections_total、
// gb_auth_*、gb_nats_* 等）区分但风格一致，便于同一套 Prometheus/Grafana 同时抓两边。
// 端点 /metrics 与 C++ admin 面一样支持可选 Bearer token（config.yml 的 admin.token）。
package metrics

import (
	"crypto/subtle"
	"net/http"
	"strconv"
	"time"

	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promhttp"
)

// Registry 持有独立 Registry（不混入 Go runtime / process 默认采集器，输出更可控）。
type Registry struct {
	reg                 *prometheus.Registry
	httpRequests        *prometheus.CounterVec
	httpDuration        *prometheus.HistogramVec
	httpInFlight        prometheus.Gauge
	natsPublished       prometheus.Counter
	natsCalls           *prometheus.CounterVec
	natsDuration        prometheus.Histogram
	natsConnected       prometheus.Gauge
	etcdConnected       prometheus.Gauge
	etcdConnectFailures prometheus.Counter
	etcdOperations      *prometheus.CounterVec
}

// New 构造并注册 Go 服务全部内置指标。version 写入 gb_go_build_info。
func New(service string, appType, instanceID int, version string) *Registry {
	start := time.Now()
	r := &Registry{reg: prometheus.NewRegistry()}
	if version == "" {
		version = "dev"
	}

	r.httpRequests = prometheus.NewCounterVec(prometheus.CounterOpts{
		Name: "gb_go_http_requests_total",
		Help: "Total HTTP requests handled by the Go service.",
	}, []string{"method", "route", "code"})
	r.httpDuration = prometheus.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "gb_go_http_request_duration_seconds",
		Help:    "HTTP request handling latency in seconds.",
		Buckets: []float64{0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5},
	}, []string{"method", "route"})
	r.httpInFlight = prometheus.NewGauge(prometheus.GaugeOpts{
		Name: "gb_go_http_requests_in_flight",
		Help: "Current number of in-flight HTTP requests.",
	})
	r.natsPublished = prometheus.NewCounter(prometheus.CounterOpts{
		Name: "gb_go_nats_messages_published_total",
		Help: "Total NATS messages published by the Go service.",
	})
	r.natsCalls = prometheus.NewCounterVec(prometheus.CounterOpts{
		Name: "gb_go_nats_calls_total",
		Help: "Total NATS request/reply calls by result (ok/timeout/unavailable/no_responders/error).",
	}, []string{"result"})
	r.natsDuration = prometheus.NewHistogram(prometheus.HistogramOpts{
		Name:    "gb_go_nats_call_duration_seconds",
		Help:    "NATS request/reply round-trip latency in seconds.",
		Buckets: []float64{0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5},
	})
	r.natsConnected = prometheus.NewGauge(prometheus.GaugeOpts{
		Name: "gb_go_nats_connected",
		Help: "NATS connection state (1=connected).",
	})
	r.etcdConnected = prometheus.NewGauge(prometheus.GaugeOpts{
		Name: "gb_go_etcd_connected",
		Help: "etcd connection state (1=connected).",
	})
	r.etcdConnectFailures = prometheus.NewCounter(prometheus.CounterOpts{
		Name: "gb_go_etcd_connect_failures_total",
		Help: "Total etcd connect failures.",
	})
	r.etcdOperations = prometheus.NewCounterVec(prometheus.CounterOpts{
		Name: "gb_go_etcd_operations_total",
		Help: "Total etcd KV/watch/lease operations by op and result (ok/error).",
	}, []string{"op", "result"})
	buildInfo := prometheus.NewGaugeVec(prometheus.GaugeOpts{
		Name: "gb_go_build_info",
		Help: "Build/process identity of the Go service (always 1).",
	}, []string{"service", "app_type", "instance", "version"})
	uptime := prometheus.NewGaugeFunc(prometheus.GaugeOpts{
		Name: "gb_go_uptime_seconds",
		Help: "Seconds since the Go service started.",
	}, func() float64 { return time.Since(start).Seconds() })

	r.reg.MustRegister(
		r.httpRequests, r.httpDuration, r.httpInFlight,
		r.natsPublished, r.natsCalls, r.natsDuration, r.natsConnected,
		r.etcdConnected, r.etcdConnectFailures, r.etcdOperations,
		buildInfo, uptime,
	)
	buildInfo.WithLabelValues(service, strconv.Itoa(appType), strconv.Itoa(instanceID), version).Set(1)
	return r
}

// Handler 返回 /metrics 的 http.Handler；token 非空时要求 Bearer 鉴权（对齐 C++ admin 面）。
func (r *Registry) Handler(token string) http.Handler {
	h := promhttp.HandlerFor(r.reg, promhttp.HandlerOpts{})
	if token == "" {
		return h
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

// ── httpapi.HTTPRecorder 实现 ────────────────────────────────────────────

func (r *Registry) IncInFlight() { r.httpInFlight.Inc() }
func (r *Registry) DecInFlight() { r.httpInFlight.Dec() }
func (r *Registry) ObserveHTTP(method, route string, code int, seconds float64) {
	r.httpRequests.WithLabelValues(method, route, strconv.Itoa(code)).Inc()
	r.httpDuration.WithLabelValues(method, route).Observe(seconds)
}

// ── natsclient.Metrics 实现 ──────────────────────────────────────────────

func (r *Registry) IncNatsPublished() { r.natsPublished.Inc() }
func (r *Registry) ObserveNatsCall(seconds float64, result string) {
	r.natsCalls.WithLabelValues(result).Inc()
	r.natsDuration.Observe(seconds)
}
func (r *Registry) SetNatsConnected(v float64) { r.natsConnected.Set(v) }

// ── etcdclient.Metrics 实现 ──────────────────────────────────────────────

func (r *Registry) SetEtcdConnected(v float64) { r.etcdConnected.Set(v) }
func (r *Registry) IncEtcdConnectFailures()    { r.etcdConnectFailures.Inc() }
func (r *Registry) ObserveEtcdOperation(op, result string) {
	r.etcdOperations.WithLabelValues(op, result).Inc()
}
