package metrics

import "github.com/prometheus/client_golang/prometheus"

// NatsMetrics 负责 NATS 发布/请求应答与连接状态指标（gb_go_nats_*）。
type NatsMetrics struct {
	published prometheus.Counter
	calls     *prometheus.CounterVec
	duration  prometheus.Histogram
	connected prometheus.Gauge
}

// NewNatsMetrics 构造并注册 NATS 分组指标。
func NewNatsMetrics(reg *prometheus.Registry) *NatsMetrics {
	m := &NatsMetrics{
		published: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "gb_go_nats_messages_published_total",
			Help: "Total NATS messages published by the Go service.",
		}),
		calls: prometheus.NewCounterVec(prometheus.CounterOpts{
			Name: "gb_go_nats_calls_total",
			Help: "Total NATS request/reply calls by result (ok/timeout/unavailable/no_responders/error).",
		}, []string{"result"}),
		duration: prometheus.NewHistogram(prometheus.HistogramOpts{
			Name:    "gb_go_nats_call_duration_seconds",
			Help:    "NATS request/reply round-trip latency in seconds.",
			Buckets: []float64{0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5},
		}),
		connected: prometheus.NewGauge(prometheus.GaugeOpts{
			Name: "gb_go_nats_connected",
			Help: "NATS connection state (1=connected).",
		}),
	}
	reg.MustRegister(m.published, m.calls, m.duration, m.connected)
	return m
}

// IncNatsPublished / ObserveNatsCall / SetNatsConnected 实现 natsclient.Metrics。
func (m *NatsMetrics) IncNatsPublished() { m.published.Inc() }
func (m *NatsMetrics) ObserveNatsCall(seconds float64, result string) {
	m.calls.WithLabelValues(result).Inc()
	m.duration.Observe(seconds)
}
func (m *NatsMetrics) SetNatsConnected(v float64) { m.connected.Set(v) }
