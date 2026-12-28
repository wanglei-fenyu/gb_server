package metrics

import "github.com/prometheus/client_golang/prometheus"

// EtcdMetrics 负责 etcd 连接与 KV/watch/lease 操作指标（gb_go_etcd_*）。
type EtcdMetrics struct {
	connected       prometheus.Gauge
	connectFailures prometheus.Counter
	operations      *prometheus.CounterVec
}

// NewEtcdMetrics 构造并注册 etcd 分组指标。
func NewEtcdMetrics(reg *prometheus.Registry) *EtcdMetrics {
	m := &EtcdMetrics{
		connected: prometheus.NewGauge(prometheus.GaugeOpts{
			Name: "gb_go_etcd_connected",
			Help: "etcd connection state (1=connected).",
		}),
		connectFailures: prometheus.NewCounter(prometheus.CounterOpts{
			Name: "gb_go_etcd_connect_failures_total",
			Help: "Total etcd connect failures.",
		}),
		operations: prometheus.NewCounterVec(prometheus.CounterOpts{
			Name: "gb_go_etcd_operations_total",
			Help: "Total etcd KV/watch/lease operations by op and result (ok/error).",
		}, []string{"op", "result"}),
	}
	reg.MustRegister(m.connected, m.connectFailures, m.operations)
	return m
}

// SetEtcdConnected / IncEtcdConnectFailures / ObserveEtcdOperation 实现 etcdclient.Metrics。
func (m *EtcdMetrics) SetEtcdConnected(v float64) { m.connected.Set(v) }
func (m *EtcdMetrics) IncEtcdConnectFailures()    { m.connectFailures.Inc() }
func (m *EtcdMetrics) ObserveEtcdOperation(op, result string) {
	m.operations.WithLabelValues(op, result).Inc()
}
