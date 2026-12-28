package metrics

import (
	"strconv"
	"time"

	"github.com/prometheus/client_golang/prometheus"
)

// BuildMetrics 负责进程身份与运行时长指标（gb_go_build_info / gb_go_uptime_seconds）。
// 与 C++ 侧 Metrics 门面里的 gb_build_info / gb_uptime_seconds 对应。
type BuildMetrics struct {
	info   *prometheus.GaugeVec
	uptime prometheus.GaugeFunc
}

// NewBuildMetrics 构造并注册构建信息与 uptime 指标；start 决定 uptime 起点。
func NewBuildMetrics(reg *prometheus.Registry, service string, appType, instanceID int,
	version string, start time.Time) *BuildMetrics {
	if version == "" {
		version = "dev"
	}
	uptime := prometheus.NewGaugeFunc(prometheus.GaugeOpts{
		Name: "gb_go_uptime_seconds",
		Help: "Seconds since the Go service started.",
	}, func() float64 { return time.Since(start).Seconds() })
	m := &BuildMetrics{
		info: prometheus.NewGaugeVec(prometheus.GaugeOpts{
			Name: "gb_go_build_info",
			Help: "Build/process identity of the Go service (always 1).",
		}, []string{"service", "app_type", "instance", "version"}),
		uptime: uptime,
	}
	reg.MustRegister(m.info, m.uptime)
	m.info.WithLabelValues(service, strconv.Itoa(appType), strconv.Itoa(instanceID), version).Set(1)
	return m
}
