module;
#include <async_simple/coro/FutureAwaiter.h>
#include <libpq-fe.h>
#include <algorithm>
#include <cstring>
#include <sstream>

#include <memory>
#include <functional>
#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <string>
#include <vector>
#include <string_view>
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
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 异步管道：AsyncOp 结构、libpq 非阻塞发送 + Boost.Asio reactor 状态机。

namespace gb
{

// =========================================================================
// AsyncOp 内部结构
// =========================================================================

struct PgConnection::AsyncOp {
    using Callback = std::function<void(DbResult)>;
    using SendFn   = std::function<bool(PGconn*)>;

    SendFn     send_fn;    // 仅入队时使用
    Callback   callback;
    bool       flushing = true;   // true = 仍在 flush 阶段
};

// 为方便函数定义
using AsyncOpSendFn   = std::function<bool(PGconn*)>;
using AsyncOpCallback = std::function<void(DbResult)>;

// =========================================================================
// 异步管道 — libpq 非阻塞模式 + Boost.Asio reactor
//
// 完整流程：
//   1. PQsendQuery / PQsendQueryParams  → 立即返回（非阻塞）
//   2. PQflush       → 若返回 1，等待 socket 可写后重试
//   3. PQconsumeInput → 读取服务端数据
//   4. PQisBusy      → 若返回 1，等待 socket 可读后重试
//   5. PQgetResult   → 收集结果（循环）
//   6. callback(result) → 触发回调
//   7. StartNext()   → 处理队列中下一个请求
// =========================================================================

void PgConnection::StartSend(AsyncOpSendFn send_fn, AsyncOpCallback callback)
{
    // 已有操作在进行 → 入队等待
    if (op_active_) {
        auto op          = std::make_shared<AsyncOp>();
        op->send_fn      = std::move(send_fn);
        op->callback     = std::move(callback);
        op->flushing     = true;
        pending_ops_.push(std::move(op));
        return;
    }

    op_active_ = true;

    if (!conn_ || PQstatus(conn_) != CONNECTION_OK) {
        callback(DbResult::Error("Connection not available"));
        MarkBrokenOnIo();
        StartNext();
        return;
    }

    auto op         = std::make_shared<AsyncOp>();
    op->callback    = std::move(callback);
    op->flushing    = true;

    if (!send_fn(conn_)) {
        op->callback(DbResult::Error(PQerrorMessage(conn_)));
        MarkBrokenOnIo();
        StartNext();
        return;
    }

    ContinueOp(std::move(op));
}

void PgConnection::ContinueOp(std::shared_ptr<AsyncOp> op)
{
    auto self = shared_from_this();

    // ── 阶段 1：Flush（确保所有数据已发送） ────────────────────────────
    if (op->flushing) {
        int status = PQflush(conn_);
        if (status == -1) {
            op->callback(DbResult::Error(PQerrorMessage(conn_)));
            MarkBrokenOnIo();
            StartNext();
            return;
        }
        if (status == 1) {
            // 数据未发完 → 等待 socket 可写
            auto sock = WrapPgSocket();
            if (!sock) {
                op->callback(DbResult::Error("PQsocket failed"));
                MarkBrokenOnIo();
                StartNext();
                return;
            }
            sock->async_wait(Asio::ip::tcp::socket::wait_write,
                [this, self, sock, op](const Asio::error_code& ec) mutable {
                    sock->release();
                    if (ec) {
                        op->callback(DbResult::Error(
                            "socket write: " + ec.message()));
                        MarkBrokenOnIo();
                        StartNext();
                        return;
                    }
                    ContinueOp(op);
                });
            return;
        }
        // Flush 完成 → 进入消费阶段
        op->flushing = false;
    }

    // ── 阶段 2：消费输入 ──────────────────────────────────────────────
    if (PQconsumeInput(conn_) == 0) {
        op->callback(DbResult::Error(PQerrorMessage(conn_)));
        MarkBrokenOnIo();
        StartNext();
        return;
    }

    if (PQisBusy(conn_)) {
        // 结果未就绪 → 等待 socket 可读
        auto sock = WrapPgSocket();
        if (!sock) {
            op->callback(DbResult::Error("PQsocket failed"));
            MarkBrokenOnIo();
            StartNext();
            return;
        }
        sock->async_wait(Asio::ip::tcp::socket::wait_read,
            [this, self, sock, op](const Asio::error_code& ec) mutable {
                sock->release();
                if (ec) {
                    op->callback(DbResult::Error(
                        "socket read: " + ec.message()));
                    MarkBrokenOnIo();
                    StartNext();
                    return;
                }
                ContinueOp(op);
            });
        return;
    }

    // ── 阶段 3：收集结果 ──────────────────────────────────────────────
    DbResult final_result = DbResult::Error("no result");
    while (PGresult* res = PQgetResult(conn_)) {
        auto parsed = ParseResult(res);
        if (parsed.is_ok()) {
            // 最后一个非错误结果胜出
            final_result = std::move(parsed);
        } else if (final_result.is_error()) {
            // 保留第一个错误
            final_result = std::move(parsed);
        }
        PQclear(res);
    }

    op->callback(std::move(final_result));
    StartNext();
}

std::shared_ptr<Asio::ip::tcp::socket> PgConnection::WrapPgSocket()
{
    auto sock    = std::make_shared<Asio::ip::tcp::socket>(io_ctx_);
    int pg_sock = PQsocket(conn_);
    if (pg_sock == -1)
        return nullptr;
    sock->assign(Asio::ip::tcp::v4(),
        static_cast<Asio::ip::tcp::socket::native_handle_type>(pg_sock));
    return sock;
}

void PgConnection::StartNext()
{
    op_active_ = false;
    if (!pending_ops_.empty()) {
        auto next = std::move(pending_ops_.front());
        pending_ops_.pop();
        auto send_fn  = std::move(next->send_fn);
        auto callback = std::move(next->callback);
        StartSend(std::move(send_fn), std::move(callback));
    }
}

} // namespace gb
