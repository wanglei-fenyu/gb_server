#pragma once
// 网络消息指标：收发计数、字节数、发送失败、分发前丢弃。
#include "observability/metric_group.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gb::metrics
{

class MessageMetrics : public MetricGroup
{
public:
    MessageMetrics() : MessageMetrics(Registry::Instance()) {}
    explicit MessageMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_messages_received_total", "Total network messages received and dispatched.");
        Help("gb_messages_sent_total", "Total network messages fully sent to peers.");
        Help("gb_messages_send_failed_total", "Total network message sends that failed.");
        Help("gb_messages_bytes_received_total", "Total application bytes received (meta + payload).");
        Help("gb_messages_bytes_sent_total", "Total encoded bytes sent to peers.");
        Help("gb_messages_dropped_total", "Total network messages dropped before handling.");
    }

    /// IO 层收到一帧：meta + payload 字节数一起计入。
    void OnReceived(int meta_size, int64_t data_size) const
    {
        reg_.Inc("gb_messages_received_total");
        if (meta_size > 0 || data_size > 0)
            reg_.Inc("gb_messages_bytes_received_total",
                     static_cast<double>(meta_size + data_size));
    }

    void OnSent(size_t encoded_bytes) const
    {
        reg_.Inc("gb_messages_sent_total");
        if (encoded_bytes > 0)
            reg_.Inc("gb_messages_bytes_sent_total", static_cast<double>(encoded_bytes));
    }

    void OnSendFailed() const { reg_.Inc("gb_messages_send_failed_total"); }

    /// reason: invalid_meta / no_worker / no_handler / no_rpc_handler / unknown_worker
    void OnDropped(std::string_view reason) const
    {
        reg_.Inc("gb_messages_dropped_total", {{"reason", reason}});
    }
};

} // namespace gb::metrics
