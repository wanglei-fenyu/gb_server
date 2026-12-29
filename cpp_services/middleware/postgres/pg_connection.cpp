module;
#include <source_location>
#include <async_simple/coro/FutureAwaiter.h>
#include <libpq-fe.h>
#include <algorithm>
#include <cstring>

#include <atomic>
#include <chrono>
#include <memory>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <asio/steady_timer.hpp>
#include <string>
#include <vector>
#include <string_view>
#include <concurrentqueue.h>
#include <functional>
#include <queue>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 生命周期与连接管理：构造/析构、DbConnection 接口、自动重连、内部工具。

namespace gb
{

// =========================================================================
// 构造 / 析构
// =========================================================================

PgConnection::PgConnection(Asio::io_context& io_ctx)
    : io_ctx_(io_ctx)
    , reconnect_timer_(io_ctx_)
{
}

PgConnection::~PgConnection()
{
    CloseSync();
}

// =========================================================================
// DbConnection 接口实现
// =========================================================================

bool PgConnection::ConnectSync(const DbConfig& cfg)
{
    config_ = cfg;
    closed_.store(false);
    if (IsOnIoThread())
        CancelReconnectOnIo();

    if (conn_) {
        PQfinish(conn_);
        conn_ = nullptr;
    }

    auto conn_str = BuildPgConnString(cfg);
    conn_ = PQconnectdb(conn_str.c_str());
    if (!conn_ || PQstatus(conn_) != CONNECTION_OK) {
        gb::log::Error(std::source_location::current(), "[PgConnection] connect failed: {}",
                  conn_ ? PQerrorMessage(conn_) : "PQconnectdb returned null");
        SetConnectedState(false);
        return false;
    }

    PQsetnonblocking(conn_, 1);
    SetConnectedState(true);
    reconnect_attempt_ = 0;
    gb::log::Info(std::source_location::current(), "[PgConnection] connected to {}:{}/{}",
             config_.host, config_.port, config_.database);
    return true;
}

void PgConnection::SetAutoReconnect(bool enabled)
{
    auto_reconnect_.store(enabled);
    auto weak = weak_from_this();
    Asio::post(io_ctx_, [weak, enabled]() {
        auto self = weak.lock();
        if (!self)
            return;
        auto* p = static_cast<PgConnection*>(self.get());
        if (!enabled)
        {
            p->CancelReconnectOnIo();
            p->reconnect_attempt_ = 0;
            return;
        }
        p->closed_.store(false);
        if (!p->IsConnected())
            p->ScheduleReconnectOnIo();
    });
}

bool PgConnection::IsOnIoThread() const
{
    return io_ctx_.get_executor().running_in_this_thread();
}

bool PgConnection::SetConnectedState(bool value)
{
    const bool prev = connected_.exchange(value);
    if (prev != value)
    {
        static std::atomic<int64_t> connected_count{0};
        const int64_t now = value
            ? connected_count.fetch_add(1, std::memory_order_relaxed) + 1
            : connected_count.fetch_sub(1, std::memory_order_relaxed) - 1;
        gb::metrics::Metrics::Instance().Pg().SetConnected(static_cast<size_t>(now));
    }
    return prev;
}

void PgConnection::CancelReconnectOnIo()
{
    if (reconnect_pending_)
        reconnect_timer_.cancel();
    reconnect_pending_ = false;
}

void PgConnection::ScheduleReconnectOnIo()
{
    if (!auto_reconnect_.load() || closed_.load())
        return;
    if (reconnect_pending_ || IsConnected())
        return;
    if (config_.host.empty() || config_.port <= 0 || io_ctx_.stopped())
        return;

    const int shift = static_cast<int>(std::min<uint32_t>(reconnect_attempt_, 4));
    const int delay = std::min(kReconnectMaxDelayMs, kReconnectInitialDelayMs << shift);
    ++reconnect_attempt_;
    reconnect_pending_ = true;
    reconnect_timer_.expires_after(std::chrono::milliseconds(delay));

    std::weak_ptr<DbConnection> weak = weak_from_this();
    gb::log::Info(std::source_location::current(), "[PgConnection] reconnect scheduled in {}ms (attempt {}) {}:{}",
             delay, reconnect_attempt_, config_.host, config_.port);
    reconnect_timer_.async_wait([weak](const Asio::error_code& ec) {
        if (ec)
            return;
        auto self = weak.lock();
        if (!self)
            return;
        static_cast<PgConnection*>(self.get())->TryReconnectOnIo();
    });
}

void PgConnection::TryReconnectOnIo()
{
    reconnect_pending_ = false;
    if (closed_.load() || !auto_reconnect_.load() || IsConnected())
        return;
    if (config_.host.empty() || config_.port <= 0)
        return;

    gb::log::Info(std::source_location::current(), "[PgConnection] reconnecting {}:{} (attempt {})",
             config_.host, config_.port, reconnect_attempt_);
    gb::metrics::Metrics::Instance().Pg().OnReconnectAttempt();
    if (ConnectSync(config_))
    {
        gb::metrics::Metrics::Instance().Pg().OnReconnectSuccess();
        gb::log::Info(std::source_location::current(), "[PgConnection] reconnected to {}:{}/{}",
                 config_.host, config_.port, config_.database);
    }
    else
    {
        ScheduleReconnectOnIo();
    }
}

void PgConnection::MarkBrokenOnIo()
{
    const bool was_connected = SetConnectedState(false);
    if (was_connected)
        gb::log::Warn(std::source_location::current(), "[PgConnection] connection lost: {}:{} (auto-reconnect={})",
                 config_.host, config_.port, auto_reconnect_.load());
    if (!closed_.load())
        ScheduleReconnectOnIo();
}

async_simple::coro::Lazy<bool> PgConnection::Connect(const DbConfig& cfg)
{
    auto self = shared_from_this();
    co_return co_await gb::CallbackAwaiter<bool>(
        [this, self, cfg](std::function<void(bool)> done) mutable {
            Asio::post(io_ctx_, [this, self, cfg,
                                 done = std::move(done)]() mutable {
                bool ok = ConnectSync(cfg);
                if (!ok)
                    ScheduleReconnectOnIo();
                done(ok);
            });
        });
}

async_simple::coro::Lazy<void> PgConnection::Close()
{
    auto self = shared_from_this();
    co_await gb::CallbackAwaiter<void>(
        [this, self](std::function<void()> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                CloseSync();
                done();
            });
        });
}

bool PgConnection::IsConnected() const
{
    if (!conn_ || !connected_.load())
        return false;
    return PQstatus(conn_) == CONNECTION_OK;
}

async_simple::coro::Lazy<bool> PgConnection::Reset()
{
    auto self = shared_from_this();
    auto cfg = config_;
    co_return co_await gb::CallbackAwaiter<bool>(
        [this, self, cfg](std::function<void(bool)> done) mutable {
            Asio::post(io_ctx_, [this, self, cfg,
                                 done = std::move(done)]() mutable {
                CloseSync();
                bool ok = ConnectSync(cfg);
                if (!ok)
                    ScheduleReconnectOnIo();
                done(ok);
            });
        });
}

// =========================================================================
// 内部工具
// =========================================================================

void PgConnection::CloseSync()
{
    closed_.store(true);
    if (IsOnIoThread())
        CancelReconnectOnIo();
    SetConnectedState(false);
    if (conn_) {
        PQfinish(conn_);
        conn_ = nullptr;
    }
}

} // namespace gb
