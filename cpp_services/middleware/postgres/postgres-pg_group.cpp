module;
#include <source_location>
#include <algorithm>
#include <future>
#include <memory>
#include <utility>

#include <string_view>
#include <vector>
#include <atomic>
#include <functional>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <string>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <chrono>
#include <queue>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.log;
import gb.net.base;
namespace gb
{

PgConnectionGroup::PgConnectionGroup(Asio::io_context& io_ctx)
    : io_ctx_(io_ctx)
{
}

void PgConnectionGroup::Init(size_t n)
{
    conns_.clear();
    const size_t count = std::max<size_t>(n, 1);
    conns_.reserve(count);
    for (size_t i = 0; i < count; ++i)
        conns_.push_back(std::make_shared<PgConnection>(io_ctx_));
    next_.store(0, std::memory_order_relaxed);
}

std::shared_ptr<PgConnection> PgConnectionGroup::Primary() const
{
    return conns_.empty() ? nullptr : conns_.front();
}

std::shared_ptr<PgConnection> PgConnectionGroup::Pick()
{
    const size_t n = conns_.size();
    if (n == 0)
        return nullptr;
    const size_t start = next_.fetch_add(1, std::memory_order_relaxed) % n;
    for (size_t i = 0; i < n; ++i)
    {
        auto conn = conns_[(start + i) % n];
        if (conn && conn->IsConnected())
            return conn;
    }
    return nullptr;
}

std::shared_ptr<PgConnection> PgConnectionGroup::Acquire()
{
    return Pick();
}

size_t PgConnectionGroup::HealthyCount() const
{
    size_t count = 0;
    for (const auto& conn : conns_)
    {
        if (conn && conn->IsConnected())
            ++count;
    }
    return count;
}

void PgConnectionGroup::ConnectPrimary(const DbConfig& cfg, ConnectCb cb)
{
    auto conn = Primary();
    if (!conn)
    {
        if (cb) cb(false);
        return;
    }
    conn->SetAutoReconnect(true);
    conn->AsyncConnect(cfg, [cb = std::move(cb)](bool ok) {
        if (cb) cb(ok);
    });
}

void PgConnectionGroup::ConnectRest(const DbConfig& cfg)
{
    if (conns_.size() <= 1)
        return;
    auto self = shared_from_this();
    for (size_t i = 1; i < conns_.size(); ++i)
    {
        auto conn = conns_[i];
        conn->SetAutoReconnect(true);
        conn->AsyncConnect(cfg, [self, i, db = cfg.database](bool ok) {
            if (ok)
                gb::log::Info(std::source_location::current(), "[PgGroup] connected (db={}, slot={})", db, i);
            else
                gb::log::Warn(std::source_location::current(), "[PgGroup] connect failed (db={}, slot={}), auto-reconnecting", db, i);
        });
    }
}

void PgConnectionGroup::AsyncClose(CloseCb cb)
{
    if (conns_.empty())
    {
        if (cb) cb();
        return;
    }
    auto remaining = std::make_shared<std::atomic<size_t>>(conns_.size());
    auto done = [remaining, cb = std::move(cb)]() {
        if (remaining->fetch_sub(1, std::memory_order_acq_rel) == 1 && cb)
            cb();
    };
    for (auto& conn : conns_)
        conn->AsyncClose(done);
}

void PgConnectionGroup::AsyncQuery(std::string_view sql,
                                   std::function<void(DbResult)> cb)
{
    auto conn = Pick();
    if (!conn)
    {
        Asio::post(io_ctx_, [cb = std::move(cb)]() {
            if (cb) cb(DbResult::Error("no healthy pg connection"));
        });
        return;
    }
    conn->AsyncQuery(sql, std::move(cb));
}

void PgConnectionGroup::AsyncQuery(std::string_view sql,
                                   const std::vector<DbValue>& params,
                                   std::function<void(DbResult)> cb)
{
    auto conn = Pick();
    if (!conn)
    {
        Asio::post(io_ctx_, [cb = std::move(cb)]() {
            if (cb) cb(DbResult::Error("no healthy pg connection"));
        });
        return;
    }
    conn->AsyncQuery(sql, params, std::move(cb));
}

void PgConnectionGroup::AsyncExecute(std::string_view sql,
                                     std::function<void(uint64_t)> cb)
{
    auto conn = Pick();
    if (!conn)
    {
        Asio::post(io_ctx_, [cb = std::move(cb)]() {
            if (cb) cb(0);
        });
        return;
    }
    conn->AsyncExecute(sql, std::move(cb));
}

// ── 阻塞同步接口 ──────────────────────────────────────────────────────────

bool PgConnectionGroup::ConnectPrimarySync(const DbConfig& cfg)
{
    if (io_ctx_.get_executor().running_in_this_thread())
    {
        gb::log::Warn(std::source_location::current(), "[PgGroup] ConnectPrimarySync must not be called from pg io thread");
        return false;
    }
    if (io_ctx_.stopped() || !Primary())
        return false;

    auto promise = std::make_shared<std::promise<bool>>();
    auto future  = promise->get_future();
    ConnectPrimary(cfg, [promise](bool ok) { promise->set_value(ok); });
    return future.get();
}

DbResult PgConnectionGroup::QuerySync(std::string_view sql)
{
    if (io_ctx_.get_executor().running_in_this_thread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");
    auto conn = Pick();
    if (!conn)
        return DbResult::Error("no healthy pg connection");
    return conn->QuerySync(sql);
}

DbResult PgConnectionGroup::QuerySync(std::string_view sql,
                                      const std::vector<DbValue>& params)
{
    if (io_ctx_.get_executor().running_in_this_thread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");
    auto conn = Pick();
    if (!conn)
        return DbResult::Error("no healthy pg connection");
    return conn->QuerySync(sql, params);
}

DbResult PgConnectionGroup::ExecuteSync(std::string_view sql)
{
    if (io_ctx_.get_executor().running_in_this_thread())
        return DbResult::Error("pg sync API must not be called from pg io thread");
    if (io_ctx_.stopped())
        return DbResult::Error("pg io_context stopped");
    auto conn = Pick();
    if (!conn)
        return DbResult::Error("no healthy pg connection");
    return conn->ExecuteSync(sql);
}

} // namespace gb
