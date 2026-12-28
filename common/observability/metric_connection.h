#pragma once
// TCP 连接指标：gb_connections_total / gb_connections_current。
#include "observability/metric_group.h"

#include <cstddef>

namespace gb::metrics
{

class ConnectionMetrics : public MetricGroup
{
public:
    ConnectionMetrics() : ConnectionMetrics(Registry::Instance()) {}
    explicit ConnectionMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_connections_total", "Total accepted TCP connections.");
        Help("gb_connections_current", "Current active TCP connections.");
    }

    /// 新连接接入：accepted +1，并把当前连接数更新为连接表的 size。
    void OnAccepted(size_t current_connections) const
    {
        reg_.Inc("gb_connections_total");
        reg_.SetGauge("gb_connections_current", static_cast<double>(current_connections));
    }

    void OnClosed(size_t current_connections) const
    {
        reg_.SetGauge("gb_connections_current", static_cast<double>(current_connections));
    }

    void OnCleared() const { reg_.SetGauge("gb_connections_current", 0.0); }
};

} // namespace gb::metrics
