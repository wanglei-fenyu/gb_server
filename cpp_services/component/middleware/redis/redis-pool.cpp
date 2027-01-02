module;
#include <source_location>
#include <mutex>

#include <string>
#include <memory>
#include <utility>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cstdint>
#include <vector>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.net.base;
import gb.net.io;
RedisConnectionPool::RedisConnectionPool(Asio::io_context& io_ctx)
    : io_ctx_(io_ctx)
{
}

RedisConnectionPool::~RedisConnectionPool()
{
    CloseAll();
}

RedisConnectionPool::ConnectionSnapshot RedisConnectionPool::LoadConnections() const
{
    return connections_.load(std::memory_order_acquire);
}

void RedisConnectionPool::StoreConnections(ConnectionList list)
{
    connections_.store(std::make_shared<const ConnectionList>(std::move(list)),
                       std::memory_order_release);
}

bool RedisConnectionPool::Init(const RedisConfig& cfg)
{
    config_ = cfg;

    int pool_size = (cfg.pool_size > 0) ? cfg.pool_size : 1;
    ConnectionList next;
    next.reserve(static_cast<size_t>(pool_size));

    for (int i = 0; i < pool_size; ++i)
    {
        // 共享池已注册时，每条连接轮询取一个 io_context，连接分散到多个 worker
        Asio::io_context* shared = gb::ProcessIoContext::TryGet();
        auto conn = std::make_shared<RedisConnection>(shared ? *shared : io_ctx_);
        // 连接级自动重连：连接失败/断线后在后台指数退避重试，无需池轮询
        conn->SetAutoReconnect(true);
        bool ok = conn->Connect(cfg);

        if (!ok)
        {
            gb::log::Warn(std::source_location::current(), "Redis pool connection [{}/{}] failed (will auto-reconnect in background): {}:{}",
                     i + 1, pool_size, cfg.host, cfg.port);
        }
        else
        {
            gb::log::Info(std::source_location::current(), "Redis pool connection [{}/{}] connected: {}:{}/{}",
                     i + 1, pool_size, cfg.host, cfg.port, cfg.db_index);
        }
        next.push_back(std::move(conn));
    }

    StoreConnections(std::move(next));

    const int healthy = CountHealthy();
    gb::log::Info(std::source_location::current(), "RedisConnectionPool initialized: {} connection(s), {} healthy",
             pool_size, healthy);

    return healthy > 0;
}

void RedisConnectionPool::InitAsync(const RedisConfig& cfg)
{
    config_ = cfg;

    int pool_size = (cfg.pool_size > 0) ? cfg.pool_size : 1;
    ConnectionList next;
    next.reserve(static_cast<size_t>(pool_size));

    for (int i = 0; i < pool_size; ++i)
    {
        Asio::io_context* shared = gb::ProcessIoContext::TryGet();
        auto conn = std::make_shared<RedisConnection>(shared ? *shared : io_ctx_);
        conn->SetAutoReconnect(true);
        const std::string host = cfg.host;
        const int         port = cfg.port;
        const int         db   = cfg.db_index;
        const int         idx  = i + 1;
        conn->ConnectAsync(cfg, [idx, pool_size, host, port, db](bool ok) {
            if (ok)
                gb::log::Info(std::source_location::current(), "Redis pool connection [{}/{}] connected: {}:{}/{}", idx, pool_size, host, port, db);
            else
                gb::log::Warn(std::source_location::current(), "Redis pool connection [{}/{}] failed (auto-reconnecting): {}:{}", idx, pool_size, host, port);
        });
        next.push_back(std::move(conn));
    }
    gb::log::Info(std::source_location::current(), "RedisConnectionPool async init started: {} connection(s)", pool_size);

    StoreConnections(std::move(next));
}

void RedisConnectionPool::CloseAll()
{
    ConnectionSnapshot old = connections_.exchange(
        std::make_shared<const ConnectionList>(), std::memory_order_acq_rel);
    std::vector<ConnectionSnapshot> retired;
    {
        std::lock_guard<std::mutex> lock(retired_mutex_);
        retired.swap(retired_);
    }
    if (old)
    {
        for (const auto& conn : *old)
        {
            if (conn)
                conn->Disconnect();
        }
    }
    // retired 中的连接已由 Quiesce() 断开（manual_close 已置位、重连已取消），
    // 这里只释放持有引用；连接析构函数负责最终回收（必要时与 IO 线程做屏障）。
    // old / retired 在函数返回时析构。
    gb::log::Info(std::source_location::current(), "RedisConnectionPool closed all connections");
}

void RedisConnectionPool::Quiesce()
{
    ConnectionSnapshot old = connections_.exchange(
        std::make_shared<const ConnectionList>(), std::memory_order_acq_rel);
    if (!old || old->empty())
        return;
    {
        // 先登记再断开：断开时同步触发的命令回调仍可能查询连接池（此时 GetConnection 已返回空）。
        std::lock_guard<std::mutex> lock(retired_mutex_);
        retired_.push_back(old);
    }
    for (const auto& conn : *old)
    {
        if (conn)
            conn->Disconnect();
    }
    gb::log::Info(std::source_location::current(), "RedisConnectionPool quiesced {} connection(s)", old->size());
}

void RedisConnectionPool::ReleaseOnStoppedIo()
{
    ConnectionSnapshot active = connections_.exchange(
        std::make_shared<const ConnectionList>(), std::memory_order_acq_rel);
    std::vector<ConnectionSnapshot> retired;
    {
        std::lock_guard<std::mutex> lock(retired_mutex_);
        retired.swap(retired_);
    }
    auto mark = [](const ConnectionSnapshot& snapshot) {
        if (!snapshot)
            return;
        for (const auto& conn : *snapshot)
        {
            if (conn)
                conn->ReleaseOnStoppedIo();
        }
    };
    mark(active);
    for (const auto& snapshot : retired)
        mark(snapshot);
    // active / retired 在函数返回时析构，连接析构直接清理 hiredis 上下文与 socket。
    gb::log::Info(std::source_location::current(), "RedisConnectionPool released connections on stopped IO");
}

RedisConnection* RedisConnectionPool::GetConnection()
{
    const ConnectionSnapshot snapshot = LoadConnections();
    if (!snapshot || snapshot->empty())
        return nullptr;

    const auto& conns = *snapshot;
    const size_t size = conns.size();
    // round-robin: 每次取下一个索引
    const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed) % size;
    RedisConnection* conn = conns[idx].get();

    if (conn && conn->IsConnected())
        return conn;

    // 当前连接断开，尝试其他连接
    for (size_t i = 0; i < size; ++i)
    {
        const size_t try_idx = (idx + 1 + i) % size;
        RedisConnection* try_conn = conns[try_idx].get();
        if (try_conn && try_conn->IsConnected())
            return try_conn;
    }

    return nullptr;
}

bool RedisConnectionPool::IsHealthy() const
{
    return CountHealthy() > 0;
}

int RedisConnectionPool::CountHealthy() const
{
    const ConnectionSnapshot snapshot = LoadConnections();
    if (!snapshot)
        return 0;
    int count = 0;
    for (const auto& conn : *snapshot)
    {
        if (conn && conn->IsConnected())
            ++count;
    }
    return count;
}

int RedisConnectionPool::Size() const
{
    const ConnectionSnapshot snapshot = LoadConnections();
    return snapshot ? static_cast<int>(snapshot->size()) : 0;
}
