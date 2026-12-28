#pragma once
// gateway_server 业务指标（每个 GatewayHandlers 实例持有一份）。
#include "observability/metric_group.h"

#include <string_view>

namespace gb::metrics
{

class GatewayMetrics : public MetricGroup
{
public:
    GatewayMetrics() : GatewayMetrics(Registry::Instance()) {}
    explicit GatewayMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_gateway_ping_total", "Total heartbeat pings handled by gateway_server.");
        Help("gb_gateway_echo_total", "Total game echoes delivered to clients by gateway_server.");
        Help("gb_gateway_forward_total", "Total messages forwarded by gateway_server.");
        Help("gb_gateway_msg_dropped_total", "Total messages dropped by gateway_server.");
        Help("gb_gateway_offline_notify_total", "Total offline notifications by target and result.");
    }

    void OnPing() const { reg_.Inc("gb_gateway_ping_total"); }
    void OnEcho() const { reg_.Inc("gb_gateway_echo_total"); }
    void OnForward(std::string_view target) const
    {
        reg_.Inc("gb_gateway_forward_total", {{"target", target}});
    }
    void OnDropped(std::string_view reason) const
    {
        reg_.Inc("gb_gateway_msg_dropped_total", {{"reason", reason}});
    }
    void OnOfflineNotify(std::string_view target, std::string_view result) const
    {
        reg_.Inc("gb_gateway_offline_notify_total",
                 {{"target", target}, {"result", result}});
    }
};

} // namespace gb::metrics
