#pragma once
// RPC 指标：发起/完成/超时/取消/失败计数与端到端时延直方图。
#include "observability/metric_group.h"

namespace gb::metrics
{

class RpcMetrics : public MetricGroup
{
public:
    RpcMetrics() : RpcMetrics(Registry::Instance()) {}
    explicit RpcMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_rpc_calls_total", "Total RPC calls initiated.");
        Help("gb_rpc_completed_total", "Total RPC calls completed with a response.");
        Help("gb_rpc_timeout_total", "Total RPC calls that timed out.");
        Help("gb_rpc_cancelled_total", "Total RPC calls cancelled by caller.");
        Help("gb_rpc_failed_total", "Total RPC calls failed before sending.");
        Help("gb_rpc_duration_seconds", "RPC round-trip latency in seconds (completed calls).");
    }

    void OnCallStarted() const { reg_.Inc("gb_rpc_calls_total"); }
    void OnCompleted(double seconds) const
    {
        reg_.Inc("gb_rpc_completed_total");
        reg_.Observe("gb_rpc_duration_seconds", seconds);
    }
    void OnTimeout() const { reg_.Inc("gb_rpc_timeout_total"); }
    void OnCancelled() const { reg_.Inc("gb_rpc_cancelled_total"); }
    void OnFailed() const { reg_.Inc("gb_rpc_failed_total"); }
};

} // namespace gb::metrics
