#pragma once
// 背压指标：因目标 Worker 过载而被暂停接收的连接数。
#include "observability/metric_group.h"

#include <cstddef>

namespace gb::metrics
{

class BackpressureMetrics : public MetricGroup
{
public:
    BackpressureMetrics() : BackpressureMetrics(Registry::Instance()) {}
    explicit BackpressureMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_backpressure_paused_sessions",
             "Sessions paused because target worker is overloaded.");
    }

    void SetPausedSessions(size_t count) const
    {
        reg_.SetGauge("gb_backpressure_paused_sessions", static_cast<double>(count));
    }
};

} // namespace gb::metrics
