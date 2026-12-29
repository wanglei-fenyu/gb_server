// ============================================================================
// gb.base.metrics : service — 连接/消息/RPC/背压/认证/游戏/网关/场景/Lua 热重载指标
// ============================================================================
module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

export module gb.base.metrics : service;
import :core;
import :group;
export {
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
        Help("gb_scene_ping_total", "Total scene heartbeat ping requests handled.");
        Help("gb_scene_heartbeat_timeout_total", "Total players removed from scenes on heartbeat or idle timeout.");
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
    void OnPing() const { reg_.Inc("gb_scene_ping_total"); }
    void OnHeartbeatTimeout(std::string_view reason) const
    {
        reg_.Inc("gb_scene_heartbeat_timeout_total", {{"reason", reason}});
    }
};

} // namespace gb::metrics
} // export
