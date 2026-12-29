// ============================================================================
// gb.middleware.postgres : pg_group — PgConnectionGroup 单库连接组
// ============================================================================
module;
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <vector>
#include <string_view>
#include <memory>
#include <atomic>
#include <functional>
#include <cstddef>

export module gb.middleware.postgres : pg_group;
import gb.base.define;
import gb.net.base;
import :config;
import :pg_connection;
import :result;
import :value;
export {
// ============================================================================
// cpp_services/component/middleware/postgres/postgres-pg_group.cppm — 单个 database 的连接组
//
// 形态与 RedisConnectionPool 一致：池不创建/管理 IO 线程，只在一组已经具备
// 「非阻塞 libpq + Asio reactor + pending_ops_ 串行队列 + 自动重连」的
// PgConnection 上做 round-robin 分发。
//
//   - 业务侧：AsyncQuery / AsyncExecute 与 PgConnection 同签名，调用方无感知
//   - 启动期：Primary() 固定第 0 条，DDL / migration 只在它上面串行执行
//   - 事务：Acquire() 返回一条连接由调用方持有，事务期间不会轮换
//
// 连接串统一由调用方用带 schema 的 DbConfig 传入，dev/test/prod 隔离不因
// 连接数变化而改变。
// ============================================================================


namespace gb
{

class PgConnectionGroup final : public std::enable_shared_from_this<PgConnectionGroup>
{
public:
    using ConnectCb = std::function<void(bool ok)>;
    using CloseCb   = std::function<void()>;

    explicit PgConnectionGroup(Asio::io_context& io_ctx);

    /// 建立 n 条连接对象（n<1 时按 1 处理），不发起连接。第 0 条固定为主连接。
    void Init(size_t n);

    size_t Size() const noexcept { return conns_.size(); }
    size_t HealthyCount() const;

    /// 主连接：启动期 DDL / migration 专用，永远返回同一条。
    std::shared_ptr<PgConnection> Primary() const;
    /// 事务用：返回一条健康连接由调用方持有，整个事务期间不参与轮换。
    std::shared_ptr<PgConnection> Acquire();

    /// 只连主连接，完成后回调（回调在 io_context 线程上）。
    void ConnectPrimary(const DbConfig& cfg, ConnectCb cb);
    /// 其余连接并行建连；失败由连接级自动重连自愈，不阻塞启动流程。
    void ConnectRest(const DbConfig& cfg);
    /// 关闭全部连接，全部完成后回调（幂等）。
    void AsyncClose(CloseCb cb);

    // ── 与 PgConnection 同签名的转发 API ──────────────────────────────────
    void AsyncQuery(std::string_view sql, std::function<void(DbResult)> cb);
    void AsyncQuery(std::string_view sql, const std::vector<DbValue>& params,
                    std::function<void(DbResult)> cb);
    void AsyncExecute(std::string_view sql, std::function<void(uint64_t)> cb);

    // ── 阻塞同步接口（仅供非 Worker 线程：离线工具 / 启动脚本 / 单测）──────
    // 内部基于异步接口等待回调；无健康连接 / IO 线程调用 / io_context 已停止
    // 时立即返回错误。禁止在所属 IO 线程或 Worker 帧循环中调用。
    /// 同步只连接主连接（对应 ConnectPrimary），成功返回 true。
    bool     ConnectPrimarySync(const DbConfig& cfg);
    DbResult QuerySync(std::string_view sql);
    DbResult QuerySync(std::string_view sql, const std::vector<DbValue>& params);
    DbResult ExecuteSync(std::string_view sql);

private:
    /// round-robin 选一条健康连接；全断开时返回 nullptr。
    std::shared_ptr<PgConnection> Pick();

    Asio::io_context&                              io_ctx_;
    std::vector<std::shared_ptr<PgConnection>>     conns_;
    std::atomic<size_t>                            next_{0};
};

using PgConnectionGroupPtr = std::shared_ptr<PgConnectionGroup>;

} // namespace gb
} // export
