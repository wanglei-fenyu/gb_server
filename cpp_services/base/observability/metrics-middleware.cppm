// ============================================================================
// gb.base.metrics : middleware — Redis / PostgreSQL / MongoDB / NATS / etcd 指标
// ============================================================================
module;
#include <algorithm>
#include <cstddef>
#include <string_view>

export module gb.base.metrics : middleware;
import :core;
import :group;
export {
// 外部中间件连接与重连指标：Redis / PostgreSQL / NATS / etcd。
// 每个中间件一个独立小类，指标名与 HELP 各自封装。


namespace gb::metrics
{

class RedisMetrics : public MetricGroup
{
public:
    RedisMetrics() : RedisMetrics(Registry::Instance()) {}
    explicit RedisMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_redis_connected", "Number of currently connected Redis connections.");
        Help("gb_redis_reconnect_attempts_total", "Total Redis reconnect attempts.");
        Help("gb_redis_reconnect_success_total", "Total successful Redis reconnections.");
    }

    void SetConnected(size_t count) const { reg_.SetGauge("gb_redis_connected", static_cast<double>(count)); }
    void OnReconnectAttempt() const { reg_.Inc("gb_redis_reconnect_attempts_total"); }
    void OnReconnectSuccess() const { reg_.Inc("gb_redis_reconnect_success_total"); }
};

class PgMetrics : public MetricGroup
{
public:
    PgMetrics() : PgMetrics(Registry::Instance()) {}
    explicit PgMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_pg_connected", "Number of currently connected PostgreSQL connections.");
        Help("gb_pg_reconnect_attempts_total", "Total PostgreSQL reconnect attempts.");
        Help("gb_pg_reconnect_success_total", "Total successful PostgreSQL reconnections.");
    }

    void SetConnected(size_t count) const { reg_.SetGauge("gb_pg_connected", static_cast<double>(count)); }
    void OnReconnectAttempt() const { reg_.Inc("gb_pg_reconnect_attempts_total"); }
    void OnReconnectSuccess() const { reg_.Inc("gb_pg_reconnect_success_total"); }
};

class MongoMetrics : public MetricGroup
{
public:
    MongoMetrics() : MongoMetrics(Registry::Instance()) {}
    explicit MongoMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_mongo_connected", "MongoDB connection state (1=connected).");
        Help("gb_mongo_ops_total", "Total MongoDB operations submitted.");
        Help("gb_mongo_op_errors_total", "Total MongoDB operation failures.");
        Help("gb_mongo_queue_depth", "Current MongoDB operation queue depth.");
    }

    void SetConnected(bool connected) const
    {
        reg_.SetGauge("gb_mongo_connected", connected ? 1.0 : 0.0);
    }
    void OnOp() const { reg_.Inc("gb_mongo_ops_total"); }
    void OnOpError() const { reg_.Inc("gb_mongo_op_errors_total"); }
    void SetQueueDepth(int depth) const
    {
        reg_.SetGauge("gb_mongo_queue_depth", static_cast<double>(depth));
    }
};

class NatsMetrics : public MetricGroup
{
public:
    NatsMetrics() : NatsMetrics(Registry::Instance()) {}
    explicit NatsMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_nats_connected", "NATS connection state (1=connected).");
        Help("gb_nats_disconnects_total", "Total NATS connection losses.");
        Help("gb_nats_reconnects_total", "Total NATS reconnections.");
        Help("gb_nats_messages_published_total", "Total NATS messages published.");
        Help("gb_nats_messages_dropped_total",
             "Total NATS messages dropped (disconnected publish/request, invalid meta, no worker or no handler).");
        Help("gb_nats_shard_dispatch_skipped_total",
             "Total sharded NATS messages skipped by the type dispatcher (e.g. responses).");
    }

    void SetConnected(bool connected) const { reg_.SetGauge("gb_nats_connected", connected ? 1.0 : 0.0); }
    void OnDisconnected() const
    {
        SetConnected(false);
        reg_.Inc("gb_nats_disconnects_total");
    }
    void OnReconnected() const
    {
        SetConnected(true);
        reg_.Inc("gb_nats_reconnects_total");
    }
    void OnPublished() const { reg_.Inc("gb_nats_messages_published_total"); }
    void OnDropped(std::string_view reason = {}) const
    {
        if (reason.empty())
            reg_.Inc("gb_nats_messages_dropped_total");
        else
            reg_.Inc("gb_nats_messages_dropped_total", {{"reason", reason}});
    }
    void OnShardDispatchSkipped(std::string_view reason) const
    {
        reg_.Inc("gb_nats_shard_dispatch_skipped_total", {{"reason", reason}});
    }
};

class EtcdMetrics : public MetricGroup
{
public:
    EtcdMetrics() : EtcdMetrics(Registry::Instance()) {}
    explicit EtcdMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_etcd_connected", "etcd connection state (1=connected).");
        Help("gb_etcd_connect_failures_total", "Total etcd connect failures.");
    }

    void SetConnected(bool connected) const { reg_.SetGauge("gb_etcd_connected", connected ? 1.0 : 0.0); }
    void OnConnectFailure() const { reg_.Inc("gb_etcd_connect_failures_total"); }
};

} // namespace gb::metrics
} // export
