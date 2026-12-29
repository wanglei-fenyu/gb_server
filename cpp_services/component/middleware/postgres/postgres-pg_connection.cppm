// ============================================================================
// gb.middleware.postgres : pg_connection — PgConnection（libpq 非阻塞 + 自动重连）
// ============================================================================
module;
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <cstdint>
#include <vector>
#include <string_view>
#include <memory>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <atomic>
#include <functional>
#include <queue>

export module gb.middleware.postgres : pg_connection;
import gb.base.define;
import gb.net.base;
import :config;
import :connection;
import :result;
import :value;
export {
namespace gb
{

/// PostgreSQL 异步连接（libpq 非阻塞模式 + Boost.Asio reactor）。
///
/// 线程安全说明：
///   - 所有异步方法（Connect/Query/Execute）必须在调用者协程上执行，
///     内部会切换到 IO 线程执行 libpq 操作。
///   - 析构函数线程安全。
///
class PgConnection final : public DbConnection
{
public:
    explicit PgConnection(Asio::io_context& io_ctx);
    ~PgConnection() override;

    // 禁用拷贝
    PgConnection(const PgConnection&) = delete;
    PgConnection& operator=(const PgConnection&) = delete;

    // ── DbConnection 接口 ─────────────────────────────────────────────────

    DbType type() const noexcept override { return DbType::POSTGRESQL; }

    /// 启用/禁用断线自动重连（默认关闭）。
    /// 启用后：连接失败或运行中断线时，在后台按指数退避（300ms 起，上限 5s）自动重连。
    void SetAutoReconnect(bool enabled);
    bool IsAutoReconnectEnabled() const { return auto_reconnect_.load(); }

    async_simple::coro::Lazy<bool>          Connect(const DbConfig& cfg) override;
    async_simple::coro::Lazy<void>          Close() override;
    bool                                    IsConnected() const override;
    async_simple::coro::Lazy<bool>          Reset() override;

    // ── 同步接口（供连接池在 IO 线程上使用） ──────────────────────────────

    /// 同步关闭（线程安全）。
    void CloseSync();

    /// 同步连接（在 IO 线程上直接阻塞调用，不经过 Promise/Future）。
    bool ConnectSync(const DbConfig& cfg);

    async_simple::coro::Lazy<DbResult>      Query(std::string_view sql) override;
    async_simple::coro::Lazy<DbResult>      Query(
        std::string_view sql, const std::vector<DbValue>& params) override;
    async_simple::coro::Lazy<uint64_t>      Execute(std::string_view sql) override;

    async_simple::coro::Lazy<void>          Begin() override;
    async_simple::coro::Lazy<void>          Commit() override;
    async_simple::coro::Lazy<void>          Rollback() override;

    // ── 阻塞同步接口（仅供离线工具 / 启动脚本 / 单测等非 Worker 线程）──────
    // 内部调用异步接口并阻塞调用线程等待回调；libpq 操作仍在所属 io_context
    // 线程以非阻塞方式执行。禁止在所属 IO 线程、Worker 帧循环或 Lua 协程中
    // 调用（IO 线程上调用直接返回错误）。未连接 / io_context 已停止时立即
    // 返回错误；调用方需保证 io_context 正在运行；阻塞直到操作完成或连接失败。
    DbResult QuerySync(std::string_view sql);
    DbResult QuerySync(std::string_view sql, const std::vector<DbValue>& params);
    /// 执行 DML：成功时 is_ok() 且 affected_rows() 为影响行数，失败带 error()。
    DbResult ExecuteSync(std::string_view sql);
    bool     BeginSync();
    bool     CommitSync();
    bool     RollbackSync();

    // ── 异步回调 API（供 Lua 桥接使用，基于 libpq 非阻塞模式 + Asio reactor） ──

    /// 异步连接，完成后回调 ok(bool)。
    void AsyncConnect(const DbConfig& cfg, std::function<void(bool)> callback);

    /// 异步关闭，完成后回调。
    void AsyncClose(std::function<void()> callback);

    /// 异步查询，无参数。
    void AsyncQuery(std::string_view sql, std::function<void(DbResult)> callback);

    /// 异步参数化查询。
    void AsyncQuery(std::string_view sql, const std::vector<DbValue>& params,
                    std::function<void(DbResult)> callback);

    /// 异步 DML 执行。
    void AsyncExecute(std::string_view sql, std::function<void(uint64_t)> callback);

    /// 异步 BEGIN。
    void AsyncBegin(std::function<void(bool)> callback);

    /// 异步 COMMIT。
    void AsyncCommit(std::function<void(bool)> callback);

    /// 异步 ROLLBACK。
    void AsyncRollback(std::function<void(bool)> callback);

private:
    // ── 异步管道（libpq 非阻塞模式 + Asio reactor） ──────────────────────

    struct AsyncOp;

    /// 启动一次异步操作（PQsendQuery / PQsendQueryParams）。
    /// send_fn 在 IO 线程上调用，返回 true 表示发送成功。
    void StartSend(std::function<bool(PGconn*)> send_fn,
                   std::function<void(DbResult)> callback);

    /// 继续异步管道：flush → consume → getResult 循环。
    void ContinueOp(std::shared_ptr<AsyncOp> op);

    /// 将 PQsocket() 包装为 Asio tcp::socket（不转移所有权）。
    std::shared_ptr<Asio::ip::tcp::socket> WrapPgSocket();

    /// 完成当前操作，启动队列中下一个。
    void StartNext();

    // ── 自动重连（*OnIo 方法仅允许在连接所属 io_context 线程执行）──
    bool IsOnIoThread() const;
    void ScheduleReconnectOnIo();
    void CancelReconnectOnIo();
    void TryReconnectOnIo();
    void MarkBrokenOnIo();
    /// 更新 connected_ 并同步 gb_pg_connected 指标；返回旧值。
    bool SetConnectedState(bool value);

    /// 将 PGresult 解析为 DbResult。
    static DbResult ParseResult(PGresult* res);
    /// 将 libpq 文本值转为 DbValue。
    static DbValue ToDbValue(const char* value, Oid type_oid);

private:
    static constexpr int kReconnectInitialDelayMs = 300;
    static constexpr int kReconnectMaxDelayMs     = 5000;

    Asio::io_context&           io_ctx_;
    PGconn*                            conn_        = nullptr;
    DbConfig                           config_;
    std::atomic<bool>                  connected_{false};
    std::atomic<bool>                  auto_reconnect_{false};
    std::atomic<bool>                  closed_{false};      // Close/Cleanup 主动关闭后禁止重连
    Asio::steady_timer                 reconnect_timer_;
    bool                               reconnect_pending_{false}; // 仅 IO 线程
    uint32_t                           reconnect_attempt_{0};     // 仅 IO 线程

    /// 操作队列（确保同一连接上串行执行）。
    std::queue<std::shared_ptr<AsyncOp>> pending_ops_;
    /// 当前是否有操作在进行。
    bool                                 op_active_ = false;
};

} // namespace gb
} // export
