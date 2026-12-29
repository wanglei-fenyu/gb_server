module;
#include <source_location>
#include <future>
#include <memory>
#include <utility>

#include <string_view>
#include <vector>
#include <functional>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <cstdint>
#include <string>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <queue>
#include <cstddef>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.log;
import gb.net.base;
// 同步阻塞接口：在非 Worker 线程上等待异步结果（仅供离线工具 / 启动脚本 / 单测）。


namespace gb
{

namespace
{

/// 等待一次异步回调完成；回调在连接所属 IO 线程上 set_value。
template <typename T, typename Invoke>
T WaitOnce(Invoke&& invoke)
{
    auto promise = std::make_shared<std::promise<T>>();
    auto future  = promise->get_future();
    std::function<void(T)> cb = [promise](T value) mutable { promise->set_value(std::move(value)); };
    invoke(std::move(cb));
    return future.get();
}

} // namespace

// =========================================================================
// 阻塞同步接口 — 基于异步管道等待回调
// =========================================================================

DbResult PgConnection::QuerySync(std::string_view sql)
{
    if (IsOnIoThread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (!IsConnected())
        return DbResult::Error("not connected");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");

    return WaitOnce<DbResult>([this, sql](std::function<void(DbResult)> cb) mutable {
        AsyncQuery(sql, std::move(cb));
    });
}

DbResult PgConnection::QuerySync(std::string_view sql, const std::vector<DbValue>& params)
{
    if (IsOnIoThread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (!IsConnected())
        return DbResult::Error("not connected");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");

    return WaitOnce<DbResult>([this, sql, params](std::function<void(DbResult)> cb) mutable {
        AsyncQuery(sql, params, std::move(cb));
    });
}

DbResult PgConnection::ExecuteSync(std::string_view sql)
{
    if (IsOnIoThread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (!IsConnected())
        return DbResult::Error("not connected");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");

    // 走 AsyncQuery 以保留 SQL 错误信息，成功时 affected_rows() 即影响行数。
    return WaitOnce<DbResult>([this, sql](std::function<void(DbResult)> cb) mutable {
        AsyncQuery(sql, std::move(cb));
    });
}

namespace
{

bool CanRunBoolSync(const Asio::io_context& io, bool connected, bool on_io_thread, const char* what)
{
    if (on_io_thread)
    {
        gb::log::Warn(std::source_location::current(), "[PgConnection] {} must not be called from pg io thread", what);
        return false;
    }
    if (!connected || io.stopped())
        return false;
    return true;
}

} // namespace

bool PgConnection::BeginSync()
{
    if (!CanRunBoolSync(io_ctx_, IsConnected(), IsOnIoThread(), "BeginSync"))
        return false;
    return WaitOnce<bool>([this](std::function<void(bool)> cb) mutable {
        AsyncBegin(std::move(cb));
    });
}

bool PgConnection::CommitSync()
{
    if (!CanRunBoolSync(io_ctx_, IsConnected(), IsOnIoThread(), "CommitSync"))
        return false;
    return WaitOnce<bool>([this](std::function<void(bool)> cb) mutable {
        AsyncCommit(std::move(cb));
    });
}

bool PgConnection::RollbackSync()
{
    if (!CanRunBoolSync(io_ctx_, IsConnected(), IsOnIoThread(), "RollbackSync"))
        return false;
    return WaitOnce<bool>([this](std::function<void(bool)> cb) mutable {
        AsyncRollback(std::move(cb));
    });
}

} // namespace gb
