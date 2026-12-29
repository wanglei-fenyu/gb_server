// ============================================================================
// gb.base.metrics : facade — Metrics 运维门面与内置指标 HELP 登记
// ============================================================================
module;
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>

export module gb.base.metrics : facade;
import :core;
import :service;
import :middleware;
import :runtime;
export {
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
