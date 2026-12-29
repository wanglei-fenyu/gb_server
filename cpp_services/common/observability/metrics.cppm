// ============================================================================
// gb.base.metrics — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：observability/metrics.h, observability/metric_group.h, observability/metric_auth.h, observability/metric_backpressure.h, observability/metric_connection.h, observability/metric_game.h, observability/metric_gateway.h, observability/metric_lua.h, observability/metric_message.h, observability/metric_middleware.h, observability/metric_rpc.h, observability/metric_scene.h, observability/metric_thread_pool.h, observability/metric_worker.h, observability/metric_help.h, observability/metrics_facade.h
// ============================================================================
module;
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

export module gb.base.metrics;
export {
// 轻量进程内指标注册表（无第三方依赖）：
//   - Counter：单调递增（请求数、错误数等）
//   - Gauge  ：当前值（连接数、队列长度等）
//   - Histogram：固定桶直方图（RPC 时延等，单位秒）
// 支持可选的 key="value" 标签与 # HELP 说明文本；线程安全；
// 按指标名分片加锁，高频埋点不会全表争一把锁；
// 导出 Prometheus 文本格式（text/plain; version=0.0.4）。
//
// 用法：
//   Registry::Instance().Inc("gb_connections_total");
//   Registry::Instance().SetGauge("gb_worker_queue_depth", {{"worker", "0"}}, 12);
//   Registry::Instance().Observe("gb_rpc_duration_seconds", 0.012);
//   Registry::Instance().SetHelp("gb_connections_total", "Total accepted TCP connections.");
//
// 指标名约定：snake_case，Counter 以 _total 结尾；进程级内置指标
// （uptime/build_info）由 AdminServer 的 /metrics 端点统一追加。
//
// 同一指标名只能属于一种类型（counter/gauge/histogram）；类型冲突的写入会被忽略。

namespace gb::metrics
{

/// 指标标签（key=value）。值中的 \、\"、换行在渲染时会转义。
struct Label
{
    std::string_view key;
    std::string_view value;
};

class Registry
{
public:
    static Registry& Instance();

    /// 默认构造独立注册表（单测注入用）；生产代码请使用 Instance() 单例。
    Registry() = default;

    // ── 写入 ────────────────────────────────────────────────────────────

    /// Counter 增加 delta（默认 1；delta 为负时忽略）。
    void Inc(std::string_view name, double delta = 1.0);
    void Inc(std::string_view name, std::initializer_list<Label> labels, double delta = 1.0);

    /// Gauge 设为指定值。
    void SetGauge(std::string_view name, double value);
    void SetGauge(std::string_view name, std::initializer_list<Label> labels, double value);

    /// 直方图观测（单位：秒）；桶边界见 metrics.cpp。
    void Observe(std::string_view name, double seconds);
    void Observe(std::string_view name, std::initializer_list<Label> labels, double seconds);

    /// 指标说明（# HELP 文本）；可在任意时刻调用，Render 时按指标名输出一次。
    void SetHelp(std::string_view name, std::string_view help);

    // ── 读取（测试/调试）───────────────────────────────────────────────

    double CounterValue(std::string_view name) const;
    double GaugeValue(std::string_view name) const;
    double CounterValue(std::string_view name, std::initializer_list<Label> labels) const;
    double GaugeValue(std::string_view name, std::initializer_list<Label> labels) const;
    double HistogramCount(std::string_view name) const;
    double HistogramCount(std::string_view name, std::initializer_list<Label> labels) const;

    /// 渲染 Prometheus 文本（每行以 \n 结尾；无指标时返回空串）。
    std::string Render() const;

    /// 清空全部观测数据（保留 HELP 文本），主要用于单元测试隔离。
    void Reset();

private:
    enum class Kind
    {
        Counter,
        Gauge,
        Histogram,
    };
    static constexpr size_t kHistogramBucketCount = 12;

    struct HistogramState
    {
        std::array<uint64_t, kHistogramBucketCount + 1> buckets{};
        double                                          sum   = 0.0;
        uint64_t                                        count = 0;
    };

    /// 无标签 Counter/Gauge 的原子存储单元：热路径直接 fetch_add / store，
    /// 不取分片锁、不构造 key 字符串。单元由 Shard::cells 拥有，地址稳定到 Registry 析构；
    /// Reset 后旧单元留作孤儿（值不再可达），保证并发读不会 UAF。
    struct Cell
    {
        Kind                kind = Kind::Counter;
        std::atomic<double> value{0.0};
    };

    struct Family
    {
        Kind                                  kind  = Kind::Counter;
        Cell*                                 plain = nullptr; // 无标签值（Cell 由 Shard::cells 拥有）
        std::map<std::string, double>         values;          // 带标签序列（key 非空）
        std::map<std::string, HistogramState> histograms;
    };

    /// 无标签热路径的按名缓存条目（内容匹配：hash + len + memcmp，不依赖字符串地址稳定）
    struct FastEntry
    {
        uint64_t    hash = 0;
        Cell*       cell = nullptr;
        std::string name;
    };
    struct FastSlot
    {
        std::atomic<const FastEntry*> entry{nullptr};
    };
    static constexpr size_t kFastSlots  = 1024; // 2 的幂
    static constexpr size_t kFastProbes = 6;

    /// 一个分片：独立锁 + 自己的指标族与 HELP，按指标名哈希归属。
    struct Shard
    {
        mutable std::mutex                         mutex;
        std::map<std::string, Family>              families;
        std::map<std::string, std::string>         helps;
        std::deque<std::unique_ptr<Cell>>          cells;        // 无标签 Cell arena（生命周期 = Registry）
        std::deque<std::unique_ptr<FastEntry>>     fast_entries; // 热路径缓存条目 arena
    };

    /// Render 用的快照：在分片锁内拷贝出来，渲染阶段不持锁。
    struct Snapshot
    {
        std::string name;
        Family      fam;
        std::string help;
        bool        has_help = false;
    };

    static constexpr size_t kShardCount = 16; // 必须为 2 的幂

    Shard&       ShardFor(std::string_view name);
    const Shard& ShardFor(std::string_view name) const;

    /// 取指标族；不存在则按 kind 创建；同名类型冲突返回 nullptr。
    static Family* AcquireFamily(std::map<std::string, Family>& families,
                                 const std::string& name, Kind kind);

    /// 无标签写入热路径：查/建 Cell（命中缓存时零锁零分配）；类型冲突返回 nullptr。
    Cell* AcquirePlainCell(std::string_view name, Kind kind);

    /// 无标签读取路径：未找到或类型不符时 out = 0 并返回 false。
    bool ReadPlainValue(std::string_view name, Kind kind, double& out) const;

    std::array<Shard, kShardCount> shards_;
    std::array<FastSlot, kFastSlots> fast_;
};

} // namespace gb::metrics

// 指标分组基类：统一持有 Registry 引用，并负责登记本组的 # HELP 文本。
//   - 默认指向进程全局 Registry::Instance()；
//   - 单测可传入隔离的 Registry 实例，避免全局状态互相污染；
//   - 指标名、HELP、写入语义全部收敛在对应的分组类里，业务逻辑不再出现裸字符串。


namespace gb::metrics
{

class MetricGroup
{
public:
    explicit MetricGroup(Registry& reg = Registry::Instance()) : reg_(reg) {}

protected:
    void Help(std::string_view name, std::string_view text) const { reg_.SetHelp(name, text); }

    Registry& reg_;
};

} // namespace gb::metrics

// 认证指标（db_server 的 HTTP 与 NATS 入口共用一份实例）。

namespace gb::metrics
{

class AuthMetrics : public MetricGroup
{
public:
    AuthMetrics() : AuthMetrics(Registry::Instance()) {}
    explicit AuthMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_auth_login_success_total", "Total successful logins.");
        Help("gb_auth_login_failed_total", "Total failed login attempts.");
        Help("gb_auth_register_total", "Total successful user registrations.");
        Help("gb_auth_session_issued_total", "Total session tokens issued.");
        Help("gb_auth_rate_limited_total", "Total auth requests rejected by rate limiter.");
    }

    void OnLoginSuccess() const { reg_.Inc("gb_auth_login_success_total"); }
    void OnLoginFailed() const { reg_.Inc("gb_auth_login_failed_total"); }
    void OnRegistered() const { reg_.Inc("gb_auth_register_total"); }
    void OnSessionIssued() const { reg_.Inc("gb_auth_session_issued_total"); }
    void OnRateLimited() const { reg_.Inc("gb_auth_rate_limited_total"); }
};

} // namespace gb::metrics

// 背压指标：因目标 Worker 过载而被暂停接收的连接数。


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

// TCP 连接指标：gb_connections_total / gb_connections_current。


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

// game_server 业务指标（每个 GameTcpHandlers 实例持有一份）。


namespace gb::metrics
{

class GameMetrics : public MetricGroup
{
public:
    GameMetrics() : GameMetrics(Registry::Instance()) {}
    explicit GameMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_game_client_msg_total", "Total client messages accepted and echoed by game_server.");
        Help("gb_game_client_msg_dropped_total", "Total client messages dropped by game_server.");
        Help("gb_game_player_offline_total", "Total player offline notifications by result.");
        Help("gb_game_enter_scene_total", "Total enter-scene requests by result.");
        Help("gb_game_player_data_get_total", "Total player-data get requests by result.");
        Help("gb_game_player_data_set_total", "Total player-data set requests by result.");
    }

    void OnClientMessageAccepted() const { reg_.Inc("gb_game_client_msg_total"); }
    void OnClientMessageDropped(std::string_view reason) const
    {
        reg_.Inc("gb_game_client_msg_dropped_total", {{"reason", reason}});
    }
    void OnPlayerOffline(std::string_view result) const
    {
        reg_.Inc("gb_game_player_offline_total", {{"result", result}});
    }
    void OnEnterScene(std::string_view result) const
    {
        reg_.Inc("gb_game_enter_scene_total", {{"result", result}});
    }
    void OnPlayerDataGet(std::string_view result) const
    {
        reg_.Inc("gb_game_player_data_get_total", {{"result", result}});
    }
    void OnPlayerDataSet(std::string_view result) const
    {
        reg_.Inc("gb_game_player_data_set_total", {{"result", result}});
    }
};

} // namespace gb::metrics

// gateway_server 业务指标（每个 GatewayHandlers 实例持有一份）。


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

// Lua 热重载指标：重载结果计数与各 Worker 当前生效版本。


namespace gb::metrics
{

class LuaReloadMetrics : public MetricGroup
{
public:
    LuaReloadMetrics() : LuaReloadMetrics(Registry::Instance()) {}
    explicit LuaReloadMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_lua_reload_total", "Total Lua script hot-reload attempts.");
        Help("gb_lua_version_info", "Currently applied Lua script version per worker (1=active).");
    }

    void OnReload(std::string_view result) const { reg_.Inc("gb_lua_reload_total", {{"result", result}}); }

    void SetVersion(std::string_view worker, std::string_view version, bool active) const
    {
        reg_.SetGauge("gb_lua_version_info",
                      {{"worker", worker}, {"version", version}}, active ? 1.0 : 0.0);
    }
};

} // namespace gb::metrics

// 网络消息指标：收发计数、字节数、发送失败、分发前丢弃。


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

// RPC 指标：发起/完成/超时/取消/失败计数与端到端时延直方图。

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

// scene_server 业务指标（每个 SceneWorkerLogic / SceneHandlers 实例持有一份）。


namespace gb::metrics
{

class SceneMetrics : public MetricGroup
{
public:
    SceneMetrics() : SceneMetrics(Registry::Instance()) {}
    explicit SceneMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_scene_instances", "Current scene instances owned by a shard.");
        Help("gb_scene_players", "Current players hosted by a shard.");
        Help("gb_scene_enter_total", "Total scene enter operations.");
        Help("gb_scene_leave_total", "Total scene leave operations.");
        Help("gb_scene_action_total", "Total scene actions processed.");
        Help("gb_scene_enter_forward_total", "Total scene enter requests forwarded.");
        Help("gb_scene_msg_dropped_total", "Total scene messages dropped.");
        Help("gb_scene_offline_ignored_total", "Total offline notifications ignored by scene_server.");
        Help("gb_scene_offline_removed_total", "Total players removed from scenes on offline.");
    }

    void SetInstances(std::string_view worker, size_t count) const
    {
        reg_.SetGauge("gb_scene_instances", {{"worker", worker}}, static_cast<double>(count));
    }
    void SetPlayers(std::string_view worker, size_t count) const
    {
        reg_.SetGauge("gb_scene_players", {{"worker", worker}}, static_cast<double>(count));
    }
    void OnEnter() const { reg_.Inc("gb_scene_enter_total"); }
    void OnLeave() const { reg_.Inc("gb_scene_leave_total"); }
    void OnAction() const { reg_.Inc("gb_scene_action_total"); }
    void OnEnterForward() const { reg_.Inc("gb_scene_enter_forward_total"); }
    void OnDropped(std::string_view reason) const
    {
        reg_.Inc("gb_scene_msg_dropped_total", {{"reason", reason}});
    }
    void OnOfflineIgnored() const { reg_.Inc("gb_scene_offline_ignored_total"); }
    void OnOfflineRemoved() const { reg_.Inc("gb_scene_offline_removed_total"); }
};

} // namespace gb::metrics

// 抢占式线程池监控指标：配置是否启用、线程数、队列积压、任务投递/执行/丢弃与耗时。
// 由 ThreadPool 内部埋点（默认指向进程全局 Registry），Metrics 门面统一登记 HELP。


namespace gb::metrics
{

class ThreadPoolMetrics : public MetricGroup
{
public:
    ThreadPoolMetrics() : ThreadPoolMetrics(Registry::Instance()) {}
    explicit ThreadPoolMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_thread_pool_enabled", "Preemptive thread pool enabled (1=started, 0=disabled/stopped).");
        Help("gb_thread_pool_threads", "Number of running preemptive thread pool threads.");
        Help("gb_thread_pool_pending_tasks", "Number of queued preemptive thread pool tasks.");
        Help("gb_thread_pool_tasks_submitted_total", "Total tasks submitted to the preemptive thread pool.");
        Help("gb_thread_pool_tasks_executed_total", "Total tasks executed by the preemptive thread pool.");
        Help("gb_thread_pool_tasks_discarded_total",
             "Total tasks discarded because the preemptive thread pool was not running.");
        Help("gb_thread_pool_task_duration_seconds", "Preemptive thread pool task execution duration in seconds.");
    }

    /// 启动时（含未启用）记录配置态；队列初始为 0 也登记，
    /// 这样 Grafana 的「队列积压」面板在未启用时显示 0 而不是 No data。
    void OnStarted(size_t threads) const
    {
        reg_.SetGauge("gb_thread_pool_enabled", threads > 0 ? 1.0 : 0.0);
        reg_.SetGauge("gb_thread_pool_threads", static_cast<double>(threads));
        SetPending(0);
    }

    void OnStopped() const
    {
        reg_.SetGauge("gb_thread_pool_enabled", 0.0);
        reg_.SetGauge("gb_thread_pool_threads", 0.0);
        SetPending(0);
    }

    void SetPending(size_t count) const
    {
        reg_.SetGauge("gb_thread_pool_pending_tasks", static_cast<double>(count));
    }

    void OnSubmitted(size_t pending) const
    {
        reg_.Inc("gb_thread_pool_tasks_submitted_total");
        SetPending(pending);
    }

    void OnExecuted(double seconds, size_t pending) const
    {
        reg_.Inc("gb_thread_pool_tasks_executed_total");
        reg_.Observe("gb_thread_pool_task_duration_seconds", seconds);
        SetPending(pending);
    }

    void OnDiscarded() const { reg_.Inc("gb_thread_pool_tasks_discarded_total"); }
};

} // namespace gb::metrics

// 单个 Worker 的运行指标（每 Worker 一个实例，只由所属 Worker 线程调用）：
//   - 每帧写入队列深度/过载/挂起 RPC；
//   - 线程 CPU 占用率、任务速率、帧耗时按 1s 窗口汇总后写入，避免每帧反复抢全局锁。


namespace gb::metrics
{

class WorkerMetrics : public MetricGroup
{
public:
    explicit WorkerMetrics(std::string worker_label,
                           Registry& reg = Registry::Instance());

    /// 每帧采样一次；frame_ms 为本帧 ProcessFrame 的耗时（毫秒）。
    void SampleFrame(size_t queue_depth, bool overloaded, size_t pending_rpcs, double frame_ms);

    /// 每从事件队列取出并执行一个任务调用一次。
    void OnTaskExecuted() { ++tasks_in_window_; }

private:
    static uint64_t CurrentThreadCpuTimeNs();

    std::string worker_label_;
    std::chrono::steady_clock::time_point window_start_{std::chrono::steady_clock::time_point::min()};
    uint64_t    last_cpu_ns_{0};
    uint64_t    tasks_in_window_{0};
    uint64_t    frames_in_window_{0};
    double      frame_ms_sum_{0.0};
    double      frame_ms_max_{0.0};
};

} // namespace gb::metrics

// 内置指标说明（# HELP）集中登记。
// 由 AdminServer 的 /metrics 端点在渲染前调用（幂等，仅首次执行登记）。
namespace gb::metrics
{

/// 为项目内置的全部 gb_* 指标设置 HELP 文本。
void RegisterBuiltinHelp();

} // namespace gb::metrics

// 运维监控门面：按指标域聚合各小类，统一持有全局 Registry 并输出 /metrics 文本。
//
// 使用方式：
//   基础设施（网络/Worker/中间件）：gb::metrics::Metrics::Instance().Connections().OnAccepted(n);
//   业务处理器（game/gateway/scene/db）：在对象内部持有对应 XxxMetrics 实例，按需构造。
//
// 所有指标名、标签、# HELP 均收敛在 common/observability/metric_*.h，
// 业务逻辑与 AdminServer 都不再直接拼指标字符串。


namespace gb::metrics
{

class Metrics
{
public:
    static Metrics& Instance();

    /// 单测可注入独立 Registry；生产使用全局单例。
    explicit Metrics(Registry& reg = Registry::Instance());
    Metrics(const Metrics&)            = delete;
    Metrics& operator=(const Metrics&) = delete;

    /// 登记所有内置指标的 # HELP（幂等）。
    void RegisterHelp();

    /// 设置构建信息（gb_build_info 的 app/version 标签），由 AdminServer::Start 调用。
    void SetBuildInfo(std::string_view app, std::string_view version);

    /// 渲染完整 Prometheus 文本（含进程级 uptime/build_info 与 Registry 中的全部指标）。
    std::string Render() const;

    // ── 基础设施指标分组 ────────────────────────────────────────────────
    ConnectionMetrics&   Connections()   { return connections_; }
    MessageMetrics&      Messages()      { return messages_; }
    RpcMetrics&          Rpc()           { return rpc_; }
    BackpressureMetrics& Backpressure()  { return backpressure_; }
    RedisMetrics&        Redis()         { return redis_; }
    PgMetrics&           Pg()            { return pg_; }
    NatsMetrics&         Nats()          { return nats_; }
    EtcdMetrics&         Etcd()          { return etcd_; }
    LuaReloadMetrics&    LuaReload()     { return lua_reload_; }
    AuthMetrics&         Auth()          { return auth_; }
    ThreadPoolMetrics&   ThreadPool()    { return thread_pool_; }

private:
    static std::string EscapeLabel(std::string_view value);

    Registry&                                  reg_;
    ConnectionMetrics                          connections_;
    MessageMetrics                             messages_;
    RpcMetrics                                 rpc_;
    BackpressureMetrics                        backpressure_;
    RedisMetrics                               redis_;
    PgMetrics                                  pg_;
    NatsMetrics                                nats_;
    EtcdMetrics                                etcd_;
    LuaReloadMetrics                           lua_reload_;
    AuthMetrics                                auth_;
    ThreadPoolMetrics                          thread_pool_;

    mutable std::mutex                         build_mutex_;
    std::string                                app_name_;
    std::string                                version_;
    const std::chrono::steady_clock::time_point started_at_{std::chrono::steady_clock::now()};
};

} // namespace gb::metrics
} // export
