module;
#include <source_location>
#include <memory>
#include <string>
#include <utility>

#include <asio.hpp>

module gb.runtime.redis;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
namespace gb
{

RedisRuntime& RedisRuntime::Instance()
{
    static RedisRuntime instance;
    return instance;
}

RedisRuntime::~RedisRuntime()
{
    Close();
}

bool RedisRuntime::InitFromConfig(std::string& err)
{
    RedisConfig cfg;
    if (!LoadRedisConfig(cfg, err))
        return false;
    Asio::io_context* io = ProcessIoContext::TryGet();
    if (!io)
    {
        err = "process io context not ready";
        return false;
    }
    return Init(cfg, *io, err);
}

bool RedisRuntime::Init(const RedisConfig& cfg, Asio::io_context& fallback_io, std::string& err)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (pool_.load(std::memory_order_acquire))
        return true;

    err.clear();
    auto pool = std::make_shared<RedisConnectionPool>(fallback_io);
    pool->InitAsync(cfg); // 立即返回；每条连接后台建连并自动重连
    config_ = cfg;
    pool_.store(std::move(pool), std::memory_order_release);
    gb::log::Info(std::source_location::current(),
                  "RedisRuntime: async pool init started (host={}:{} db={} pool_size={} timeout={}ms)",
                  cfg.host, cfg.port, cfg.db_index, cfg.pool_size, cfg.timeout_ms);
    return true;
}

void RedisRuntime::Close()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<RedisConnectionPool> pool = pool_.exchange(nullptr, std::memory_order_acq_rel);
    if (!pool)
        return;
    pool->CloseAll();
    gb::log::Info(std::source_location::current(), "RedisRuntime: pool closed");
}

bool RedisRuntime::IsInitialized() const
{
    return static_cast<bool>(pool_.load(std::memory_order_acquire));
}

bool RedisRuntime::IsHealthy() const
{
    auto pool = pool_.load(std::memory_order_acquire);
    return pool && pool->IsHealthy();
}

int RedisRuntime::ConnectionCount() const
{
    auto pool = pool_.load(std::memory_order_acquire);
    return pool ? pool->Size() : 0;
}

RedisConnection* RedisRuntime::GetConnection()
{
    auto pool = pool_.load(std::memory_order_acquire);
    return pool ? pool->GetConnection() : nullptr;
}

RedisConnectionPool* RedisRuntime::Pool()
{
    auto pool = pool_.load(std::memory_order_acquire);
    return pool.get();
}

} // namespace gb
