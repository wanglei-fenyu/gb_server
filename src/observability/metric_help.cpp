#include "observability/metric_help.h"
#include "observability/metrics.h"

namespace gb::metrics
{

void RegisterBuiltinHelp()
{
    static const bool once = []() {
        auto& r = Registry::Instance();

        // ── 认证（db_server）────────────────────────────────────────────
        r.SetHelp("gb_auth_login_success_total", "Total successful logins.");
        r.SetHelp("gb_auth_login_failed_total", "Total failed login attempts.");
        r.SetHelp("gb_auth_register_total", "Total successful user registrations.");
        r.SetHelp("gb_auth_session_issued_total", "Total session tokens issued.");
        r.SetHelp("gb_auth_rate_limited_total", "Total auth requests rejected by rate limiter.");

        // ── TCP 连接与消息 ──────────────────────────────────────────────
        r.SetHelp("gb_connections_total", "Total accepted TCP connections.");
        r.SetHelp("gb_connections_current", "Current active TCP connections.");
        r.SetHelp("gb_messages_received_total", "Total network messages received and dispatched.");
        r.SetHelp("gb_messages_sent_total", "Total network messages fully sent to peers.");
        r.SetHelp("gb_messages_send_failed_total", "Total network message sends that failed.");
        r.SetHelp("gb_messages_bytes_received_total",
                  "Total application bytes received (meta + payload).");
        r.SetHelp("gb_messages_bytes_sent_total", "Total encoded bytes sent to peers.");
        r.SetHelp("gb_messages_dropped_total", "Total network messages dropped before handling.");

        // ── RPC ─────────────────────────────────────────────────────────
        r.SetHelp("gb_rpc_calls_total", "Total RPC calls initiated.");
        r.SetHelp("gb_rpc_completed_total", "Total RPC calls completed with a response.");
        r.SetHelp("gb_rpc_timeout_total", "Total RPC calls that timed out.");
        r.SetHelp("gb_rpc_cancelled_total", "Total RPC calls cancelled by caller.");
        r.SetHelp("gb_rpc_failed_total", "Total RPC calls failed before sending.");
        r.SetHelp("gb_rpc_duration_seconds", "RPC round-trip latency in seconds (completed calls).");

        // ── Worker 队列 / 背压 ──────────────────────────────────────────
        r.SetHelp("gb_worker_queue_depth", "Current number of tasks queued on a worker.");
        r.SetHelp("gb_worker_overloaded", "Whether a worker is in backpressure overload (1=yes).");
        r.SetHelp("gb_worker_pending_rpcs",
                  "Current pending RPC calls awaiting response on a worker.");
        r.SetHelp("gb_worker_cpu_percent",
                  "Thread CPU usage percent of a worker over the last 1s window (0-100).");
        r.SetHelp("gb_worker_tasks_per_second",
                  "Tasks processed per second by a worker over the last 1s window.");
        r.SetHelp("gb_worker_frame_avg_ms",
                  "Average ProcessFrame duration in milliseconds over the last 1s window.");
        r.SetHelp("gb_worker_frame_max_ms",
                  "Max ProcessFrame duration in milliseconds over the last 1s window.");
        r.SetHelp("gb_backpressure_paused_sessions",
                  "Sessions paused because target worker is overloaded.");

        // ── 中间件连接与重连 ────────────────────────────────────────────
        r.SetHelp("gb_redis_connected", "Number of currently connected Redis connections.");
        r.SetHelp("gb_redis_reconnect_attempts_total", "Total Redis reconnect attempts.");
        r.SetHelp("gb_redis_reconnect_success_total", "Total successful Redis reconnections.");

        r.SetHelp("gb_pg_connected", "Number of currently connected PostgreSQL connections.");
        r.SetHelp("gb_pg_reconnect_attempts_total", "Total PostgreSQL reconnect attempts.");
        r.SetHelp("gb_pg_reconnect_success_total", "Total successful PostgreSQL reconnections.");

        r.SetHelp("gb_nats_connected", "NATS connection state (1=connected).");
        r.SetHelp("gb_nats_disconnects_total", "Total NATS connection losses.");
        r.SetHelp("gb_nats_reconnects_total", "Total NATS reconnections.");
        r.SetHelp("gb_nats_messages_published_total", "Total NATS messages published.");
        r.SetHelp("gb_nats_messages_dropped_total",
                  "Total NATS messages dropped (disconnected publish/request, invalid meta, no worker or no handler).");
        r.SetHelp("gb_nats_shard_dispatch_skipped_total",
                  "Total sharded NATS messages skipped by the type dispatcher (e.g. responses).");

        r.SetHelp("gb_etcd_connected", "etcd connection state (1=connected).");
        r.SetHelp("gb_etcd_connect_failures_total", "Total etcd connect failures.");

        // ── Lua 热重载 ──────────────────────────────────────────────────
        r.SetHelp("gb_lua_reload_total", "Total Lua script hot-reload attempts.");
        r.SetHelp("gb_lua_version_info", "Currently applied Lua script version per worker (1=active).");
        return true;
    }();
    (void)once;
}

} // namespace gb::metrics
