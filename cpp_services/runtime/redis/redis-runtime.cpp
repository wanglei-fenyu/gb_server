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
    if (initialized_ && pool_)
        return true;

    err.clear();
    auto pool = std::make_unique<RedisConnectionPool>(fallback_io);
    pool->InitAsync(cfg); // 立即返回；每条连接后台建连并自动重连
    pool_        = std::move(pool);
    config_      = cfg;
    initialized_ = true;
    gb::log::Info(std::source_location::current(),
                  "RedisRuntime: async pool init started (host={}:{} db={} pool_size={} timeout={}ms)",
                  cfg.host, cfg.port, cfg.db_index, cfg.pool_size, cfg.timeout_ms);
    return true;
}

void RedisRuntime::Close()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pool_)
        return;
    pool_->CloseAll();
    pool_.reset();
    initialized_ = false;
    gb::log::Info(std::source_location::current(), "RedisRuntime: pool closed");
}

bool RedisRuntime::IsInitialized() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return initialized_ && pool_ != nullptr;
}

bool RedisRuntime::IsHealthy() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_ && pool_->IsHealthy();
}

int RedisRuntime::ConnectionCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_ ? pool_->Size() : 0;
}

RedisConnection* RedisRuntime::GetConnection()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_ ? pool_->GetConnection() : nullptr;
}

RedisConnectionPool* RedisRuntime::Pool()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_.get();
}

} // namespace gb
