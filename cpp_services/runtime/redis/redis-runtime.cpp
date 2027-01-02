module;
#include <source_location>
#include <memory>
#include <string>
#include <utility>
#include <vector>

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
    Release();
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
    std::shared_ptr<RedisConnectionPool> pool;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool = pool_.exchange(nullptr, std::memory_order_acq_rel);
        if (!pool)
            return;
        // 先转为 retired：GetConnection()/Pool() 立即失效，但对象存活到 Release()。
        retired_pools_.push_back(pool);
    }
    // 锁外断开：Disconnect 会同步回调挂起命令的调用方，回调里再查询 Runtime 不应死锁。
    pool->Quiesce();
    gb::log::Info(std::source_location::current(), "RedisRuntime: pool quiesced (connections retained until Release)");
}

void RedisRuntime::Release()
{
    std::vector<std::shared_ptr<RedisConnectionPool>> pools;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 活跃池也一并释放：IO 线程已停止，直接走“IO 已停止”清理路径，不再走 Disconnect 屏障。
        if (auto active = pool_.exchange(nullptr, std::memory_order_acq_rel))
            retired_pools_.push_back(std::move(active));
        pools.swap(retired_pools_);
    }
    // 停服阶段 4 约定：Worker/NATS 已排空、IO 线程已停止，连接析构无需等待 IO 屏障。
    // 锁外析构：连接析构可能同步回调挂起命令。
    for (const auto& pool : pools)
    {
        if (pool)
            pool->ReleaseOnStoppedIo();
    }
    if (!pools.empty())
        gb::log::Info(std::source_location::current(), "RedisRuntime: retired pools released");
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
