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

bool RedisConnectionPool::Init(const RedisConfig& cfg)
{
    config_ = cfg;
    std::lock_guard<std::recursive_mutex> lock(connections_mutex_);
    connections_.clear();

    int pool_size = (cfg.pool_size > 0) ? cfg.pool_size : 1;

    for (int i = 0; i < pool_size; ++i)
    {
        // 共享池已注册时，每条连接轮询取一个 io_context，连接分散到多个 worker
        Asio::io_context* shared = gb::ProcessIoContext::TryGet();
        auto conn = std::make_unique<RedisConnection>(shared ? *shared : io_ctx_);
        // 连接级自动重连：连接失败/断线后在后台指数退避重试，无需池轮询
        conn->SetAutoReconnect(true);
        bool ok   = conn->Connect(cfg);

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
        connections_.emplace_back(std::move(conn));
    }

    const int healthy = CountHealthy();
    gb::log::Info(std::source_location::current(), "RedisConnectionPool initialized: {} connection(s), {} healthy",
             pool_size, healthy);

    return healthy > 0;
}

void RedisConnectionPool::InitAsync(const RedisConfig& cfg)
{
    config_ = cfg;
    std::lock_guard<std::recursive_mutex> lock(connections_mutex_);
    connections_.clear();

    int pool_size = (cfg.pool_size > 0) ? cfg.pool_size : 1;
    for (int i = 0; i < pool_size; ++i)
    {
        Asio::io_context* shared = gb::ProcessIoContext::TryGet();
        auto conn = std::make_unique<RedisConnection>(shared ? *shared : io_ctx_);
        conn->SetAutoReconnect(true);
        RedisConnection* raw = conn.get();
        const std::string host = cfg.host;
        const int         port = cfg.port;
        const int         db   = cfg.db_index;
        const int         idx  = i + 1;
        raw->ConnectAsync(cfg, [idx, pool_size, host, port, db](bool ok) {
            if (ok)
                gb::log::Info(std::source_location::current(), "Redis pool connection [{}/{}] connected: {}:{}/{}", idx, pool_size, host, port, db);
            else
                gb::log::Warn(std::source_location::current(), "Redis pool connection [{}/{}] failed (auto-reconnecting): {}:{}", idx, pool_size, host, port);
        });
        connections_.emplace_back(std::move(conn));
    }
    gb::log::Info(std::source_location::current(), "RedisConnectionPool async init started: {} connection(s)", pool_size);
}

void RedisConnectionPool::CloseAll()
{
    std::lock_guard<std::recursive_mutex> lock(connections_mutex_);
    for (auto& conn : connections_)
    {
        if (conn)
            conn->Disconnect();
    }
    connections_.clear();
    gb::log::Info(std::source_location::current(), "RedisConnectionPool closed all connections");
}

RedisConnection* RedisConnectionPool::GetConnection()
{
    std::lock_guard<std::recursive_mutex> lock(connections_mutex_);
    if (connections_.empty())
        return nullptr;

    size_t size = connections_.size();
    // round-robin: 每次取下一个索引
    size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed) % size;
    auto*  conn = connections_[idx].get();

    if (conn && conn->IsConnected())
        return conn;

    // 当前连接断开，尝试其他连接
    for (size_t i = 0; i < size; ++i)
    {
        size_t try_idx = (idx + 1 + i) % size;
        auto*  try_conn = connections_[try_idx].get();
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
    std::lock_guard<std::recursive_mutex> lock(connections_mutex_);
    int count = 0;
    for (auto& conn : connections_)
    {
        if (conn && conn->IsConnected())
            ++count;
    }
    return count;
}
