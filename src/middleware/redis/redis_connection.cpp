#include "redis_connection.h"
#include "define/define.h"
#include "redis_value.h"
#include "log/log.h"
#include "observability/metrics.h"
#include "observability/trace.h"
#include <async_simple/coro/FutureAwaiter.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>

// ════════════════════════════════════════════════════════════════════════
// 匿名辅助：安全数值转换（避免异常逃逸到 hiredis 回调）
// ════════════════════════════════════════════════════════════════════════

namespace
{

double SafeStod(const std::string& s)
{
    if (s.empty())
        return 0.0;
    char* end = nullptr;
    double v  = std::strtod(s.c_str(), &end);
    if (end == s.c_str())
    {
        LOG_ERROR("Redis parse double failed: \"{}\"", s);
        return 0.0;
    }
    return v;
}

int64_t SafeStoll(const std::string& s)
{
    if (s.empty())
        return 0;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (end == s.c_str())
    {
        LOG_ERROR("Redis parse int failed: \"{}\"", s);
        return 0;
    }
    return static_cast<int64_t>(v);
}

/// 将 RedisValue 转为 string 向量。兼容 RESP2（扁平数组）和 RESP3（嵌套数组）。
std::vector<std::string> ToStrArray(const RedisValue& v)
{
    std::vector<std::string> out;
    if (v.is_nil() || !v.is_array() || !v.array_val)
        return out;
    for (const auto& item : *v.array_val)
    {
        if (item.is_array())
        {
            if (item.array_val)
            {
                for (const auto& sub : *item.array_val)
                    out.push_back(sub.is_nil() ? std::string{} : sub.as_str());
            }
        }
        else
        {
            out.push_back(item.is_nil() ? std::string{} : item.as_str());
        }
    }
    return out;
}

/// 将 RedisValue 转为 (member, score) pairs。兼容 RESP2（扁平）和 RESP3（嵌套）。
std::vector<std::pair<std::string, double>> ToPairs(const RedisValue& v)
{
    std::vector<std::pair<std::string, double>> out;
    if (v.is_nil() || !v.is_array() || !v.array_val)
        return out;
    const auto& arr = *v.array_val;
    if (!arr.empty() && arr[0].is_array())
    {
        // RESP3 协议：[[member, score], ...]
        for (const auto& item : arr)
        {
            if (item.is_array() && item.array_val && item.array_val->size() >= 2)
                out.emplace_back((*item.array_val)[0].as_str(), (*item.array_val)[1].as_double());
        }
    }
    else
    {
        // RESP2 协议：[member, score, member, score, ...]
        out.reserve(arr.size() / 2);
        for (size_t i = 0; i + 1 < arr.size(); i += 2)
            out.emplace_back(arr[i].as_str(), SafeStod(arr[i + 1].as_str()));
    }
    return out;
}

/// 将 RedisValue 转为 int64_t。处理 nil（返回 0）、Int、Bool、Double、Str。
int64_t ToInt(const RedisValue& v)
{
    if (v.is_nil())
        return 0;
    if (v.is_int())
        return v.int_val;
    if (v.is_bool())
        return v.bool_val ? 1 : 0;
    if (v.is_double())
        return static_cast<int64_t>(v.dbl_val);
    if (v.is_str())
        return SafeStoll(v.str_val);
    return 0;
}

/// 将 RedisValue 转为 double。处理 nil（返回 0.0）、Int、Bool、Double、Str。
double ToDouble(const RedisValue& v)
{
    if (v.is_nil())
        return 0.0;
    if (v.is_double())
        return v.dbl_val;
    if (v.is_int())
        return static_cast<double>(v.int_val);
    if (v.is_bool())
        return v.bool_val ? 1.0 : 0.0;
    if (v.is_str())
        return SafeStod(v.str_val);
    return 0.0;
}

/// 将 RedisValue 转为 string。处理 nil（返回空串）、Str、Int、Double、Bool。
std::string ToString(const RedisValue& v)
{
    if (v.is_nil())
        return {};
    if (v.is_str())
        return v.str_val;
    if (v.is_int())
        return std::to_string(v.int_val);
    if (v.is_double())
        return std::to_string(v.dbl_val);
    if (v.is_bool())
        return v.bool_val ? "1" : "0";
    return {};
}

} // 匿名命名空间

// ════════════════════════════════════════════════════════════════════════
// 生命周期
// ════════════════════════════════════════════════════════════════════════

RedisConnection::RedisConnection(Asio::io_context& io_ctx)
    : io_ctx_(io_ctx)
    , descriptor_(io_ctx_)
    , reconnect_timer_(io_ctx_)
    , life_(std::make_shared<LifeToken>())
{
}

RedisConnection::~RedisConnection()
{
    if (life_)
        life_->alive.store(false);
    SetConnectedState(false);
    manual_close_.store(true);

    // 关键：Disconnect() 与 IO 线程上已投递的任务都可能仍持有 this。
    // 析构前必须等待 IO 线程把已入队的任务跑完（io_context 为单线程驱动，
    // 一个 barrier 即可保证此前的 handler 全部结束），否则会与析构并发访问
    // 本对象成员导致 UAF / 段错误（实测 Redis C++ API 用例在 Disconnect 后
    // 立即析构连接时崩溃）。
    bool drained = true;
    const bool on_io_thread = io_ctx_.get_executor().running_in_this_thread();
    if (on_io_thread)
    {
        CancelReconnectOnIo();
    }
    else if (!io_ctx_.stopped())
    {
        auto done = std::make_shared<std::promise<void>>();
        auto fut  = done->get_future();
        Asio::post(io_ctx_, [this, done]() {
            CancelReconnectOnIo();
            done->set_value();
        });
        if (fut.wait_for(std::chrono::milliseconds(2000)) != std::future_status::ready)
        {
            drained = false;
            LOG_WARN("[Redis] destructor barrier timeout for {}:{}", config_.host, config_.port);
        }
    }

    if (!drained)
    {
        // 超时兜底：IO 线程可能仍在运行 handler，不能释放 hiredis 上下文，
        // 只解除与本对象的关联，避免回调解引用已析构对象。
        if (async_ctx_ != nullptr)
        {
            async_ctx_->data    = nullptr;
            async_ctx_->ev.data = nullptr;
            async_ctx_          = nullptr;
        }
        ctx_alive_.store(false);
        return;
    }

    // IO 线程已静止：直接在析构线程完成释放（hiredis 已解除关联，descriptor_ 统一关 fd）。
    DisconnectInternal();
}

struct RedisConnection::ConnectChain
{
    std::promise<bool>         promise;
    std::atomic<bool>          done{false};
    int                        step{0};
    std::function<void(bool)>  on_done;
};

void RedisConnection::CompleteConnectChain(const std::shared_ptr<ConnectChain>& chain, bool ok, bool allow_reconnect)
{
    if (!chain || chain->done.exchange(true))
        return;
    SetConnectedState(ok);
    if (connect_state_ == chain)
        connect_state_.reset();
    if (ok)
    {
        if (reconnect_attempt_ > 0)
            gb::metrics::Registry::Instance().Inc("gb_redis_reconnect_success_total");
        reconnect_attempt_ = 0;
        CancelReconnectOnIo();
    }
    try
    {
        chain->promise.set_value(ok);
    }
    catch (...)
    {
    }
    if (chain->on_done)
    {
        auto cb = std::move(chain->on_done);
        chain->on_done = nullptr;
        cb(ok);
    }
    if (!ok && allow_reconnect)
        MaybeScheduleReconnectOnIo();
}

bool RedisConnection::Connect(const RedisConfig& cfg)
{
    auto chain = std::make_shared<ConnectChain>();
    auto fut   = chain->promise.get_future();
    auto life  = life_;
    config_    = cfg;
    manual_close_.store(false);
    SetConnectedState(false);

    Asio::post(io_ctx_, [this, life, chain]() {
        if (!life->alive.load())
            return;
        CancelReconnectOnIo();
        reconnect_attempt_ = 0;
        if (ctx_alive_.load())
            DisconnectInternal();
        connect_state_ = chain;
        StartConnectChain(chain);
    });

    int timeout_ms = cfg.timeout_ms + 2000;
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) == std::future_status::ready)
    {
        return fut.get();
    }

    LOG_ERROR("[Redis] Connect timeout after {}ms (fd never became writable)", timeout_ms);
    chain->done.store(true);
    FailConnect();
    return false;
}

void RedisConnection::ConnectAsync(const RedisConfig& cfg, std::function<void(bool)> on_done)
{
    auto chain = std::make_shared<ConnectChain>();
    chain->on_done = std::move(on_done);
    auto life  = life_;
    config_    = cfg;
    manual_close_.store(false);
    SetConnectedState(false);

    Asio::post(io_ctx_, [this, life, chain]() {
        if (!life->alive.load())
            return;
        CancelReconnectOnIo();
        reconnect_attempt_ = 0;
        if (ctx_alive_.load())
            DisconnectInternal();
        connect_state_ = chain;
        StartConnectChain(chain);
    });
}

void RedisConnection::SetAutoReconnect(bool enabled)
{
    auto_reconnect_.store(enabled);
    auto life = life_;
    Asio::post(io_ctx_, [this, life, enabled]() {
        if (!life || !life->alive.load())
            return;
        if (enabled)
        {
            if (!connected_.load())
                MaybeScheduleReconnectOnIo();
        }
        else
        {
            CancelReconnectOnIo();
            reconnect_attempt_ = 0;
        }
    });
}

void RedisConnection::Disconnect()
{
    manual_close_.store(true);
    bool was_connected = SetConnectedState(false);
    if (io_ctx_.get_executor().running_in_this_thread())
    {
        // 已在连接所属 IO 线程（例如命令回调内主动断开）：直接同步清理
        CancelReconnectOnIo();
        DisconnectInternal();
    }
    else
    {
        auto life = life_;
        auto done = std::make_shared<std::promise<void>>();
        auto fut  = done->get_future();
        Asio::post(io_ctx_, [this, life, done]() {
            if (life && life->alive.load())
            {
                CancelReconnectOnIo();
                DisconnectInternal();
            }
            done->set_value();
        });
        // 同步等待清理完成：保证 Disconnect() 返回后连接已真正关闭，
        // 调用方紧接着析构对象或复用时不会与 IO 线程竞争。
        if (fut.wait_for(std::chrono::milliseconds(1000)) != std::future_status::ready)
        {
            LOG_WARN("[Redis] Disconnect barrier timeout for {}:{}", config_.host, config_.port);
        }
    }
    if (was_connected)
        LOG_INFO("Redis disconnected: {}:{}", config_.host, config_.port);
}

// ════════════════════════════════════════════════════════════════════════
// 自动重连（仅在连接所属 IO 线程执行）
// ════════════════════════════════════════════════════════════════════════

bool RedisConnection::SetConnectedState(bool value)
{
    const bool prev = connected_.exchange(value);
    if (prev != value)
    {
        // 进程内已连接 Redis 连接总数（连接池可能持有多个连接）
        static std::atomic<int64_t> connected_count{0};
        const int64_t now = value
            ? connected_count.fetch_add(1, std::memory_order_relaxed) + 1
            : connected_count.fetch_sub(1, std::memory_order_relaxed) - 1;
        gb::metrics::Registry::Instance().SetGauge("gb_redis_connected", static_cast<double>(now));
    }
    return prev;
}

void RedisConnection::CancelReconnectOnIo()
{
    if (reconnect_pending_)
        reconnect_timer_.cancel();
    reconnect_pending_ = false;
}

void RedisConnection::MaybeScheduleReconnectOnIo()
{
    if (!auto_reconnect_.load() || manual_close_.load() || connected_.load())
        return;
    if (reconnect_pending_ || connect_state_)
        return;
    if (!life_ || !life_->alive.load() || io_ctx_.stopped())
        return;

    const int shift = static_cast<int>(std::min<uint32_t>(reconnect_attempt_, 5));
    const int delay = std::min(kReconnectMaxDelayMs, kReconnectInitialDelayMs << shift);
    ++reconnect_attempt_;
    reconnect_pending_ = true;
    reconnect_timer_.expires_after(std::chrono::milliseconds(delay));

    auto life = life_;
    LOG_INFO("[Redis] reconnect scheduled in {}ms (attempt {}) {}:{}",
             delay, reconnect_attempt_, config_.host, config_.port);
    reconnect_timer_.async_wait([this, life](const Asio::error_code& ec) {
        if (ec || !life || !life->alive.load())
            return;
        TryReconnectOnIo();
    });
}

void RedisConnection::TryReconnectOnIo()
{
    reconnect_pending_ = false;
    if (!life_ || !life_->alive.load() || !auto_reconnect_.load() || manual_close_.load())
        return;
    if (connected_.load() || connect_state_)
        return;

    gb::metrics::Registry::Instance().Inc("gb_redis_reconnect_attempts_total");
    LOG_INFO("[Redis] reconnecting {}:{} (attempt {})",
             config_.host, config_.port, reconnect_attempt_);
    if (ctx_alive_.load() || async_ctx_ != nullptr)
        DisconnectInternal();

    auto chain = std::make_shared<ConnectChain>();
    connect_state_ = chain;
    StartConnectChain(chain);
}

// ════════════════════════════════════════════════════════════════════════
// KV — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncSet(std::string key, std::string value, AsyncCb cb)
{
    PostCommand({"SET", std::move(key), std::move(value)},
                [cb = std::move(cb)](RedisValue v) {
                    cb(v.is_error() ? v.err() : RedisError{});
                });
}

void RedisConnection::AsyncSetEx(std::string key, std::string value,
                                      int64_t ttl_seconds, AsyncCb cb)
{
    PostCommand({"SETEX", std::move(key), std::to_string(ttl_seconds), std::move(value)},
                [cb = std::move(cb)](RedisValue v) {
                    cb(v.is_error() ? v.err() : RedisError{});
                });
}

void RedisConnection::AsyncGet(std::string key, AsyncCbStr cb)
{
    PostCommand({"GET", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToString(v));
                });
}

void RedisConnection::AsyncDel(std::string key, AsyncCbInt cb)
{
    PostCommand({"DEL", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncExists(std::string key, AsyncCbBool cb)
{
    PostCommand({"EXISTS", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), false); return; }
                    cb(RedisError{}, ToInt(v) > 0);
                });
}

void RedisConnection::AsyncIncr(std::string key, AsyncCbInt cb)
{
    PostCommand({"INCR", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncIncrBy(std::string key, int64_t delta, AsyncCbInt cb)
{
    PostCommand({"INCRBY", std::move(key), std::to_string(delta)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

// ════════════════════════════════════════════════════════════════════════
// Hash — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncHSet(std::string key, std::string field,
                                    std::string value, AsyncCbInt cb)
{
    PostCommand({"HSET", std::move(key), std::move(field), std::move(value)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncHGet(std::string key, std::string field, AsyncCbStr cb)
{
    PostCommand({"HGET", std::move(key), std::move(field)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToString(v));
                });
}

void RedisConnection::AsyncHDel(std::string key, std::string field, AsyncCbInt cb)
{
    PostCommand({"HDEL", std::move(key), std::move(field)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncHKeys(std::string key, AsyncCbStrVec cb)
{
    PostCommand({"HKEYS", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToStrArray(v));
                });
}

void RedisConnection::AsyncHVals(std::string key, AsyncCbStrVec cb)
{
    PostCommand({"HVALS", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToStrArray(v));
                });
}

void RedisConnection::AsyncHLen(std::string key, AsyncCbInt cb)
{
    PostCommand({"HLEN", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

// ════════════════════════════════════════════════════════════════════════
// List — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncLPush(std::string key, std::string value, AsyncCbInt cb)
{
    PostCommand({"LPUSH", std::move(key), std::move(value)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncRPush(std::string key, std::string value, AsyncCbInt cb)
{
    PostCommand({"RPUSH", std::move(key), std::move(value)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncLPop(std::string key, AsyncCbStr cb)
{
    PostCommand({"LPOP", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToString(v));
                });
}

void RedisConnection::AsyncRPop(std::string key, AsyncCbStr cb)
{
    PostCommand({"RPOP", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToString(v));
                });
}

void RedisConnection::AsyncLLen(std::string key, AsyncCbInt cb)
{
    PostCommand({"LLEN", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

// ════════════════════════════════════════════════════════════════════════
// Sorted Set — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncZAdd(std::string key, double score,
                                    std::string member, AsyncCbInt cb)
{
    PostCommand({"ZADD", std::move(key), std::to_string(score), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZRange(std::string key, int64_t start, int64_t stop,
                                      bool with_scores, AsyncCbStrVec cb)
{
    if (with_scores)
        PostCommand({"ZRANGE", std::move(key), std::to_string(start), std::to_string(stop), "WITHSCORES"},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
    else
        PostCommand({"ZRANGE", std::move(key), std::to_string(start), std::to_string(stop)},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
}

void RedisConnection::AsyncZRevRange(std::string key, int64_t start, int64_t stop,
                                         bool with_scores, AsyncCbStrVec cb)
{
    if (with_scores)
        PostCommand({"ZREVRANGE", std::move(key), std::to_string(start), std::to_string(stop), "WITHSCORES"},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
    else
        PostCommand({"ZREVRANGE", std::move(key), std::to_string(start), std::to_string(stop)},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
}

void RedisConnection::AsyncZCard(std::string key, AsyncCbInt cb)
{
    PostCommand({"ZCARD", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZRem(std::string key, std::string member, AsyncCbInt cb)
{
    PostCommand({"ZREM", std::move(key), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZScore(std::string key, std::string member, AsyncCbDouble cb)
{
    PostCommand({"ZSCORE", std::move(key), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), -1.0); return; }
                    cb(RedisError{}, ToDouble(v));
                });
}

void RedisConnection::AsyncZRank(std::string key, std::string member, AsyncCbInt cb)
{
    PostCommand({"ZRANK", std::move(key), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), -1); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZRevRank(std::string key, std::string member, AsyncCbInt cb)
{
    PostCommand({"ZREVRANK", std::move(key), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), -1); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZCount(std::string key, double min, double max, AsyncCbInt cb)
{
    PostCommand({"ZCOUNT", std::move(key), std::to_string(min), std::to_string(max)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZIncrBy(std::string key, std::string member, double delta, AsyncCbDouble cb)
{
    PostCommand({"ZINCRBY", std::move(key), std::to_string(delta), std::move(member)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0.0); return; }
                    cb(RedisError{}, ToDouble(v));
                });
}

void RedisConnection::AsyncZRangeByScore(std::string key, double min, double max,
                                             bool with_scores, AsyncCbStrVec cb)
{
    if (with_scores)
        PostCommand({"ZRANGEBYSCORE", std::move(key), std::to_string(min), std::to_string(max), "WITHSCORES"},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
    else
        PostCommand({"ZRANGEBYSCORE", std::move(key), std::to_string(min), std::to_string(max)},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
}

void RedisConnection::AsyncZRevRangeByScore(std::string key, double min, double max,
                                                bool with_scores, AsyncCbStrVec cb)
{
    if (with_scores)
        PostCommand({"ZREVRANGEBYSCORE", std::move(key), std::to_string(max), std::to_string(min), "WITHSCORES"},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
    else
        PostCommand({"ZREVRANGEBYSCORE", std::move(key), std::to_string(max), std::to_string(min)},
                    [cb = std::move(cb)](RedisValue v) {
                        if (v.is_error()) { cb(v.err(), {}); return; }
                        cb(RedisError{}, ToStrArray(v));
                    });
}

void RedisConnection::AsyncZRemRangeByRank(std::string key, int64_t start, int64_t stop, AsyncCbInt cb)
{
    PostCommand({"ZREMRANGEBYRANK", std::move(key), std::to_string(start), std::to_string(stop)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZRemRangeByScore(std::string key, double min, double max, AsyncCbInt cb)
{
    PostCommand({"ZREMRANGEBYSCORE", std::move(key), std::to_string(min), std::to_string(max)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), 0); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncZRangeWithScores(std::string key, int64_t start, int64_t stop, AsyncCbPairs cb)
{
    PostCommand({"ZRANGE", std::move(key), std::to_string(start), std::to_string(stop), "WITHSCORES"},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToPairs(v));
                });
}

void RedisConnection::AsyncZRevRangeWithScores(std::string key, int64_t start, int64_t stop, AsyncCbPairs cb)
{
    PostCommand({"ZREVRANGE", std::move(key), std::to_string(start), std::to_string(stop), "WITHSCORES"},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), {}); return; }
                    cb(RedisError{}, ToPairs(v));
                });
}

// ════════════════════════════════════════════════════════════════════════
// Key 管理 — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncExpire(std::string key, int64_t seconds, AsyncCbBool cb)
{
    PostCommand({"EXPIRE", std::move(key), std::to_string(seconds)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), false); return; }
                    cb(RedisError{}, ToInt(v) > 0);
                });
}

void RedisConnection::AsyncTTL(std::string key, AsyncCbInt cb)
{
    PostCommand({"TTL", std::move(key)},
                [cb = std::move(cb)](RedisValue v) {
                    if (v.is_error()) { cb(v.err(), -2); return; }
                    cb(RedisError{}, ToInt(v));
                });
}

void RedisConnection::AsyncPing(AsyncCbBool cb)
{
    PostCommand({"PING"},
                [cb = std::move(cb)](RedisValue v) {
                    cb(v.is_error() ? v.err() : RedisError{}, !v.is_error());
                });
}

// ════════════════════════════════════════════════════════════════════════
// 泛型命令 — 异步回调
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::AsyncCall(const std::string& cmd,
                                    const std::vector<std::string>& args,
                                    AsyncCbGeneric cb)
{
    std::vector<std::string> argv;
    argv.reserve(1 + args.size());
    argv.push_back(cmd);
    for (const auto& a : args)
        argv.push_back(a);
    PostCommand(std::move(argv),
                [cb = std::move(cb)](RedisValue v) {
                    // 先取出错误再移动/传出 v：函数实参求值顺序未指定，
                    // 若先 move(v) 会把 error_msg 移走导致错误信息丢失。
                    RedisError ec = v.err();
                    cb(std::move(ec), std::move(v));
                });
}

void RedisConnection::AsyncEval(const std::string& script,
                                    const std::vector<std::string>& keys,
                                    const std::vector<std::string>& args,
                                    AsyncCbGeneric cb)
{
    std::vector<std::string> eval_args;
    eval_args.reserve(2 + keys.size() + args.size());
    eval_args.push_back(script);
    eval_args.push_back(std::to_string(keys.size()));
    for (const auto& k : keys)
        eval_args.push_back(k);
    for (const auto& a : args)
        eval_args.push_back(a);
    AsyncCall("EVAL", eval_args, std::move(cb));
}

// ════════════════════════════════════════════════════════════════════════
// 协程辅助
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<bool> RedisConnection::CbToLazyBool(
    std::function<void(AsyncCb)> invoker)
{
    async_simple::Promise<bool> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err) mutable {
        promise.setValue(!err);
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<std::string> RedisConnection::CbToLazyStr(
    std::function<void(AsyncCbStr)> invoker)
{
    async_simple::Promise<std::string> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, std::string val) mutable {
        promise.setValue(std::move(val));
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<int64_t> RedisConnection::CbToLazyInt(
    std::function<void(AsyncCbInt)> invoker)
{
    async_simple::Promise<int64_t> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, int64_t val) mutable {
        promise.setValue(val);
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<double> RedisConnection::CbToLazyDouble(
    std::function<void(AsyncCbDouble)> invoker)
{
    async_simple::Promise<double> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, double val) mutable {
        promise.setValue(val);
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<bool> RedisConnection::CbToLazyBoolCb(
    std::function<void(AsyncCbBool)> invoker)
{
    async_simple::Promise<bool> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, bool val) mutable {
        promise.setValue(val);
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CbToLazyStrVec(
    std::function<void(AsyncCbStrVec)> invoker)
{
    async_simple::Promise<std::vector<std::string>> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, std::vector<std::string> val) mutable {
        promise.setValue(std::move(val));
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> RedisConnection::CbToLazyPairs(
    std::function<void(AsyncCbPairs)> invoker)
{
    async_simple::Promise<std::vector<std::pair<std::string, double>>> promise;
    auto future = promise.getFuture();
    invoker([promise = std::move(promise)](RedisError err, std::vector<std::pair<std::string, double>> val) mutable {
        promise.setValue(std::move(val));
    });
    co_return co_await std::move(future);
}

// ════════════════════════════════════════════════════════════════════════
// KV — 协程接口
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<bool> RedisConnection::CoSet(std::string key, std::string value)
{
    co_return co_await CbToLazyBool([this, key = std::move(key), value = std::move(value)](AsyncCb cb) mutable {
        AsyncSet(std::move(key), std::move(value), std::move(cb));
    });
}

async_simple::coro::Lazy<bool> RedisConnection::CoSetEx(std::string key, std::string value, int64_t ttl_seconds)
{
    co_return co_await CbToLazyBool([this, key = std::move(key), value = std::move(value), ttl_seconds](AsyncCb cb) mutable {
        AsyncSetEx(std::move(key), std::move(value), ttl_seconds, std::move(cb));
    });
}

async_simple::coro::Lazy<std::string> RedisConnection::CoGet(std::string key)
{
    co_return co_await CbToLazyStr([this, key = std::move(key)](AsyncCbStr cb) mutable {
        AsyncGet(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoDel(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncDel(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<bool> RedisConnection::CoExists(std::string key)
{
    co_return co_await CbToLazyBoolCb([this, key = std::move(key)](AsyncCbBool cb) mutable {
        AsyncExists(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoIncr(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncIncr(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoIncrBy(std::string key, int64_t delta)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), delta](AsyncCbInt cb) mutable {
        AsyncIncrBy(std::move(key), delta, std::move(cb));
    });
}

// ════════════════════════════════════════════════════════════════════════
// Hash — 协程接口
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<int64_t> RedisConnection::CoHSet(std::string key, std::string field, std::string value)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), field = std::move(field), value = std::move(value)](AsyncCbInt cb) mutable {
        AsyncHSet(std::move(key), std::move(field), std::move(value), std::move(cb));
    });
}

async_simple::coro::Lazy<std::string> RedisConnection::CoHGet(std::string key, std::string field)
{
    co_return co_await CbToLazyStr([this, key = std::move(key), field = std::move(field)](AsyncCbStr cb) mutable {
        AsyncHGet(std::move(key), std::move(field), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoHDel(std::string key, std::string field)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), field = std::move(field)](AsyncCbInt cb) mutable {
        AsyncHDel(std::move(key), std::move(field), std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoHKeys(std::string key)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key)](AsyncCbStrVec cb) mutable {
        AsyncHKeys(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoHVals(std::string key)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key)](AsyncCbStrVec cb) mutable {
        AsyncHVals(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoHLen(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncHLen(std::move(key), std::move(cb));
    });
}

// ════════════════════════════════════════════════════════════════════════
// List — 协程接口
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<int64_t> RedisConnection::CoLPush(std::string key, std::string value)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), value = std::move(value)](AsyncCbInt cb) mutable {
        AsyncLPush(std::move(key), std::move(value), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoRPush(std::string key, std::string value)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), value = std::move(value)](AsyncCbInt cb) mutable {
        AsyncRPush(std::move(key), std::move(value), std::move(cb));
    });
}

async_simple::coro::Lazy<std::string> RedisConnection::CoLPop(std::string key)
{
    co_return co_await CbToLazyStr([this, key = std::move(key)](AsyncCbStr cb) mutable {
        AsyncLPop(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<std::string> RedisConnection::CoRPop(std::string key)
{
    co_return co_await CbToLazyStr([this, key = std::move(key)](AsyncCbStr cb) mutable {
        AsyncRPop(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoLLen(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncLLen(std::move(key), std::move(cb));
    });
}

// ════════════════════════════════════════════════════════════════════════
// Sorted Set — 协程接口
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<int64_t> RedisConnection::CoZAdd(std::string key, double score, std::string member)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), score, member = std::move(member)](AsyncCbInt cb) mutable {
        AsyncZAdd(std::move(key), score, std::move(member), std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoZRange(
    std::string key, int64_t start, int64_t stop, bool with_scores)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key), start, stop, with_scores](AsyncCbStrVec cb) mutable {
        AsyncZRange(std::move(key), start, stop, with_scores, std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoZRevRange(
    std::string key, int64_t start, int64_t stop, bool with_scores)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key), start, stop, with_scores](AsyncCbStrVec cb) mutable {
        AsyncZRevRange(std::move(key), start, stop, with_scores, std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZCard(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncZCard(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZRem(std::string key, std::string member)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), member = std::move(member)](AsyncCbInt cb) mutable {
        AsyncZRem(std::move(key), std::move(member), std::move(cb));
    });
}

async_simple::coro::Lazy<double> RedisConnection::CoZScore(std::string key, std::string member)
{
    co_return co_await CbToLazyDouble([this, key = std::move(key), member = std::move(member)](AsyncCbDouble cb) mutable {
        AsyncZScore(std::move(key), std::move(member), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZRank(std::string key, std::string member)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), member = std::move(member)](AsyncCbInt cb) mutable {
        AsyncZRank(std::move(key), std::move(member), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZRevRank(std::string key, std::string member)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), member = std::move(member)](AsyncCbInt cb) mutable {
        AsyncZRevRank(std::move(key), std::move(member), std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZCount(std::string key, double min, double max)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), min, max](AsyncCbInt cb) mutable {
        AsyncZCount(std::move(key), min, max, std::move(cb));
    });
}

async_simple::coro::Lazy<double> RedisConnection::CoZIncrBy(std::string key, std::string member, double delta)
{
    co_return co_await CbToLazyDouble([this, key = std::move(key), member = std::move(member), delta](AsyncCbDouble cb) mutable {
        AsyncZIncrBy(std::move(key), std::move(member), delta, std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoZRangeByScore(
    std::string key, double min, double max, bool with_scores)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key), min, max, with_scores](AsyncCbStrVec cb) mutable {
        AsyncZRangeByScore(std::move(key), min, max, with_scores, std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::string>> RedisConnection::CoZRevRangeByScore(
    std::string key, double min, double max, bool with_scores)
{
    co_return co_await CbToLazyStrVec([this, key = std::move(key), min, max, with_scores](AsyncCbStrVec cb) mutable {
        AsyncZRevRangeByScore(std::move(key), min, max, with_scores, std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZRemRangeByRank(std::string key, int64_t start, int64_t stop)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), start, stop](AsyncCbInt cb) mutable {
        AsyncZRemRangeByRank(std::move(key), start, stop, std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoZRemRangeByScore(std::string key, double min, double max)
{
    co_return co_await CbToLazyInt([this, key = std::move(key), min, max](AsyncCbInt cb) mutable {
        AsyncZRemRangeByScore(std::move(key), min, max, std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> RedisConnection::CoZRangeWithScores(
    std::string key, int64_t start, int64_t stop)
{
    co_return co_await CbToLazyPairs([this, key = std::move(key), start, stop](AsyncCbPairs cb) mutable {
        AsyncZRangeWithScores(std::move(key), start, stop, std::move(cb));
    });
}

async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> RedisConnection::CoZRevRangeWithScores(
    std::string key, int64_t start, int64_t stop)
{
    co_return co_await CbToLazyPairs([this, key = std::move(key), start, stop](AsyncCbPairs cb) mutable {
        AsyncZRevRangeWithScores(std::move(key), start, stop, std::move(cb));
    });
}

// ════════════════════════════════════════════════════════════════════════
// Key 管理 — 协程接口
// ════════════════════════════════════════════════════════════════════════

async_simple::coro::Lazy<bool> RedisConnection::CoExpire(std::string key, int64_t seconds)
{
    co_return co_await CbToLazyBoolCb([this, key = std::move(key), seconds](AsyncCbBool cb) mutable {
        AsyncExpire(std::move(key), seconds, std::move(cb));
    });
}

async_simple::coro::Lazy<int64_t> RedisConnection::CoTTL(std::string key)
{
    co_return co_await CbToLazyInt([this, key = std::move(key)](AsyncCbInt cb) mutable {
        AsyncTTL(std::move(key), std::move(cb));
    });
}

async_simple::coro::Lazy<bool> RedisConnection::CoPing()
{
    co_return co_await CbToLazyBoolCb([this](AsyncCbBool cb) mutable {
        AsyncPing(std::move(cb));
    });
}

// ════════════════════════════════════════════════════════════════════════
// 底层基础设施 — hiredis 异步 API + Boost.Asio reactor 适配
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::PostCommand(std::vector<std::string> argv,
                                   std::function<void(RedisValue)> on_reply)
{
    // trace 上下文跨线程传播：在调用线程捕获 trace_id，回调执行时还原
    if (on_reply)
        on_reply = gb::trace::WrapCallback(std::move(on_reply));

    // 所有 hiredis/连接状态操作都必须在所属 io_context 线程执行。
    // 调用方可能来自任意 Worker 线程，这里统一投递并携带生命周期令牌。
    uint64_t id   = next_cmd_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto     life = life_;
    Asio::post(io_ctx_, [this, life, id, argv = std::move(argv),
                         on_reply = std::move(on_reply)]() mutable {
        if (!life || !life->alive.load())
            return;
        PostCommandOnIo(id, std::move(argv), std::move(on_reply));
    });
}

void RedisConnection::PostCommandOnIo(uint64_t id,
                                      std::vector<std::string> argv,
                                      std::function<void(RedisValue)> on_reply)
{
    // 注意：连接握手链（OnConnectStep）在 connected_ 置位前就会调用本函数，
    // 因此这里不能检查 connected_ —— 断开后 async_ctx_ 为空，足以拒绝命令。
    if (!async_ctx_ || !ctx_alive_.load())
    {
        if (on_reply)
            on_reply(RedisValue::MakeError("not connected"));
        return;
    }

    pending_cbs_[id] = std::move(on_reply);

    std::vector<const char*> cargv;
    std::vector<size_t>      argvlen;
    cargv.reserve(argv.size());
    argvlen.reserve(argv.size());
    for (const auto& arg : argv)
    {
        cargv.push_back(arg.c_str());
        argvlen.push_back(arg.size());
    }

    int rc = redisAsyncCommandArgv(async_ctx_,
                                      CommandCallback,
                                      reinterpret_cast<void*>(static_cast<uintptr_t>(id)),
                                      static_cast<int>(cargv.size()),
                                      cargv.data(),
                                      argvlen.data());
    if (rc != REDIS_OK)
    {
        std::string err = async_ctx_ ? async_ctx_->errstr : "unknown redis error";
        LOG_ERROR("redisAsyncCommandArgv failed: {}", err);
        auto it = pending_cbs_.find(id);
        if (it != pending_cbs_.end())
        {
            auto cb = std::move(it->second);
            pending_cbs_.erase(it);
            if (cb)
                cb(RedisValue::MakeError(err));
        }
    }
}

void RedisConnection::CommandCallback(redisAsyncContext* ac, void* r, void* privdata)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (!self)
        return;

    const uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(privdata));
    auto it = self->pending_cbs_.find(id);
    if (it == self->pending_cbs_.end())
        return;
    auto cb = std::move(it->second);
    self->pending_cbs_.erase(it);
    if (!cb)
        return;

    if (!r)
    {
        cb(RedisValue::MakeError("connection closed"));
        return;
    }

    auto* reply = static_cast<redisReply*>(r);
    cb(RedisValue::FromReply(reply));
}

void RedisConnection::StartConnectChain(const std::shared_ptr<ConnectChain>& chain)
{
    async_ctx_ = redisAsyncConnect(config_.host.c_str(), config_.port);
    if (!async_ctx_ || async_ctx_->err)
    {
        LOG_ERROR("Redis async connect failed: {}",
                  async_ctx_ ? async_ctx_->errstr : "unknown error");
        if (async_ctx_)
        {
            redisAsyncFree(async_ctx_);
            async_ctx_ = nullptr;
        }
        CompleteConnectChain(chain, false);
        return;
    }

    async_ctx_->data = this;
    redisAsyncSetConnectCallback(async_ctx_, EvConnect);
    redisAsyncSetDisconnectCallback(async_ctx_, EvDisconnect);

    async_ctx_->ev.addRead  = EvAddRead;
    async_ctx_->ev.delRead  = EvDelRead;
    async_ctx_->ev.addWrite = EvAddWrite;
    async_ctx_->ev.delWrite = EvDelWrite;
    async_ctx_->ev.cleanup  = EvCleanup;
    async_ctx_->ev.data     = this;

    int fd = async_ctx_->c.fd;
    if (fd < 0)
    {
        LOG_ERROR("Redis async get fd failed");
        redisAsyncFree(async_ctx_);
        async_ctx_ = nullptr;
        CompleteConnectChain(chain, false);
        return;
    }

    ctx_alive_.store(true);
    ++io_epoch_;
    // 注意：同一 fd 只能 assign 给一个 asio socket 对象——Windows 上对同一
    // 非 OVERLAPPED socket 第二次 CreateIoCompletionPort 会返回
    // ERROR_INVALID_PARAMETER，asio 的 assign() 会抛异常（历史死锁/崩溃根因）。
    // 因此 read/write 等待共用 descriptor_，用请求标志做电平触发式重武装。
    RedisAssignHandle(descriptor_, fd);
    OnAddRead();
    // 必须注册写事件：非阻塞 connect() 的完成通过"可写"事件通知，
    // hiredis 在 redisAsyncHandleWrite 内检测 connect 结果并触发 EvConnect。
    // 此前只注册了读事件，connect 永远不会完成 → Connect() 必然超时返回 false。
    OnAddWrite();
}

void RedisConnection::FailConnect()
{
    auto life = life_;
    Asio::post(io_ctx_, [this, life]() {
        if (!life->alive.load())
            return;
        if (connect_state_)
        {
            auto chain = connect_state_;
            CompleteConnectChain(chain, false, false);
        }
        if (async_ctx_)
        {
            auto* ac   = async_ctx_;
            async_ctx_ = nullptr;
            ctx_alive_.store(false);
            if (descriptor_.is_open())
                ac->c.fd = REDIS_INVALID_FD;
            redisAsyncFree(ac);
            Asio::error_code ec;
            descriptor_.close(ec);
        }
        else
        {
            ctx_alive_.store(false);
        }
        connect_state_.reset();
        auto cbs = std::move(pending_cbs_);
        pending_cbs_.clear();
        for (auto& kv : cbs)
        {
            if (kv.second)
                kv.second(RedisValue::MakeError("connection failed"));
        }
        // 同步 Connect 超时路径下 chain->done 已被置位，CompleteConnectChain 不会再次调度
        MaybeScheduleReconnectOnIo();
    });
}

void RedisConnection::DisconnectInternal()
{
    SetConnectedState(false);
    ctx_alive_.store(false);
    ++io_epoch_;

    auto* ac   = async_ctx_;
    async_ctx_ = nullptr;
    if (ac)
    {
        // socket 句柄由 descriptor_（asio）统一关闭；先置无效，避免 hiredis
        // redisFree→redisNetClose 与 asio 双重 closesocket（句柄可能已被复用）。
        if (descriptor_.is_open())
            ac->c.fd = REDIS_INVALID_FD;
        redisAsyncFree(ac);
    }

    read_requested_  = false;
    write_requested_ = false;
    // 复用本连接对象前必须复位 in_progress，否则旧等待已取消后标志卡死，
    // 重连时 OnAddRead/OnAddWrite 会因 in_progress_ 残留而不再武装。
    read_in_progress_  = false;
    write_in_progress_ = false;

    if (connect_state_)
    {
        auto chain = connect_state_;
        CompleteConnectChain(chain, false, false);
    }
    connect_state_.reset();

    // 兜底：hiredis 释放时未触发回调的挂起命令统一报错，避免调用方永久等待
    auto cbs = std::move(pending_cbs_);
    pending_cbs_.clear();
    for (auto& kv : cbs)
    {
        if (kv.second)
            kv.second(RedisValue::MakeError("connection closed"));
    }

    // 用 close() 而非 cancel()：close() 只做 reactor 反注册 + closesocket，
    // 不调用 CancelIoEx，不会触发 select_reactor 线程死锁（见 OnCleanupEv 注释）。
    Asio::error_code ec;
    descriptor_.close(ec);
}

// ── hiredis 事件回调（静态 thunk）──

void RedisConnection::EvAddRead(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnAddRead();
}

void RedisConnection::EvDelRead(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnDelRead();
}

void RedisConnection::EvAddWrite(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnAddWrite();
}

void RedisConnection::EvDelWrite(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnDelWrite();
}

void RedisConnection::EvCleanup(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnCleanupEv();
}

void RedisConnection::EvConnect(const redisAsyncContext* ac, int status)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (self)
        self->OnConnectStatus(ac, status);
}

void RedisConnection::EvDisconnect(const redisAsyncContext* ac, int status)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (self)
        self->OnDisconnectStatus(ac, status);
}

// ── Asio IO 处理器 ──

void RedisConnection::OnAddRead()
{
    if (!async_ctx_ || !ctx_alive_)
        return;
    read_requested_ = true;
    if (read_in_progress_)
        return;
    read_in_progress_ = true;
    auto life  = life_;
    uint64_t epoch = io_epoch_;
    descriptor_.async_wait(RedisIoHandle::wait_read,
        [this, life, epoch](const Asio::error_code& ec) {
            if (!life || !life->alive.load())
                return;
            // 旧纪元（上一连接的 close 回调延迟到达）直接丢弃，否则会误杀新连接。
            if (epoch != io_epoch_)
                return;
            read_in_progress_ = false;
            // 断开/关闭后（close() 反注册触发 operation_aborted）async_ctx_ 已为空，
            // 必须直接返回，否则会向已释放的 hiredis 上下文读数据。
            if (!async_ctx_ || !ctx_alive_)
                return;
            // 等待阶段错误（如 Windows 非阻塞 connect 期间读等待返回 WSAENOTCONN）
            // 直接忽略：真正的对端断线/读写错误由 hiredis 在 handleRead/Write 内
            // 通过 errno/EOF 检测并触发 onDisconnect 回调。
            if (ec)
                return;
            redisAsyncHandleRead(async_ctx_);
            // 电平触发：仅当 hiredis 仍请求读且未被 handle 内 addRead 重新武装时补武装。
            // （hiredis 的 redisAsyncRead 每次处理完都会 addRead，这里只是兜底）
            if (read_requested_ && !read_in_progress_ && async_ctx_ && ctx_alive_)
                OnAddRead();
        });
}

void RedisConnection::OnDelRead()
{
    read_requested_ = false;
}

void RedisConnection::OnAddWrite()
{
    if (!async_ctx_ || !ctx_alive_)
        return;
    write_requested_ = true;
    if (write_in_progress_)
        return;
    write_in_progress_ = true;
    // 电平触发：socket 空闲时可写，等待触发后必须按 hiredis 的 addWrite/delWrite
    // 请求状态决定是否重新武装，否则会忙循环。
    auto life  = life_;
    uint64_t epoch = io_epoch_;
    descriptor_.async_wait(RedisIoHandle::wait_write,
        [this, life, epoch](const Asio::error_code& ec) {
            if (!life || !life->alive.load())
                return;
            if (epoch != io_epoch_)
                return;
            write_in_progress_ = false;
            // 断开/关闭后（close() 反注册触发 operation_aborted）async_ctx_ 已为空，
            // 必须直接返回，否则会向已释放的 hiredis 上下文写数据。
            if (!async_ctx_ || !ctx_alive_)
                return;
            if (ec)
                return;
            redisAsyncHandleWrite(async_ctx_);
            // 电平触发兜底：hiredis 在 redisAsyncHandleWrite 内部会自行
            // addWrite（未写完）/ delWrite（写完）。只有 hiredis 既没重新武装
            // 也没撤销时才补一次，避免无条件重武装导致的每命令多余写等待。
            if (write_requested_ && !write_in_progress_ && async_ctx_ && ctx_alive_)
                OnAddWrite();
        });
}

void RedisConnection::OnDelWrite()
{
    write_requested_ = false;
}

void RedisConnection::OnCleanupEv()
{
    // 绝不能在 hiredis 释放期间调用 descriptor_.cancel()：
    // cancel() 内部会调用 CancelIoEx(sock, 0)，而 select_reactor 线程正阻塞在
    // 本 socket 的同步 select() 上，CancelIoEx 无法取消该同步操作，会一直等待
    // → 实测死锁（OnCleanupEv called 之后永久卡住，IO 线程挂死，主线程 join 超时）。
    // 关闭统一由 DisconnectInternal 末尾的 descriptor_.close() 完成（无 CancelIoEx）。
    read_requested_  = false;
    write_requested_ = false;
}

void RedisConnection::OnSocketError(const char* reason)
{
    if (!async_ctx_ || !ctx_alive_.load())
        return;
    LOG_WARN("[Redis] socket error ({}): {}:{}", reason, config_.host, config_.port);
    // 不能仅依赖 redisAsyncFree 触发 onDisconnect：连接尚未建立（REDIS_CONNECTED
    // 未置位）时 hiredis 不会回调 onDisconnect，async_ctx_ 会悬空。这里统一走
    // DisconnectInternal 完成清理/释放，再按配置调度自动重连。
    const bool reconnect = auto_reconnect_.load() && !manual_close_.load();
    DisconnectInternal();
    if (reconnect)
        MaybeScheduleReconnectOnIo();
}

void RedisConnection::OnConnectStatus(const redisAsyncContext* ac, int status)
{
    if (status != REDIS_OK)
    {
        LOG_ERROR("Redis connect failed: {}", ac->errstr);
        if (connect_state_)
        {
            auto chain = connect_state_;
            CompleteConnectChain(chain, false);
        }
        return;
    }

    LOG_INFO("Redis connected: {}:{}", config_.host, config_.port);

    if (connect_state_)
        OnConnectStep(connect_state_, RedisValue::MakeNil());
}

void RedisConnection::OnDisconnectStatus(const redisAsyncContext* ac, int status)
{
    // 主动 DisconnectInternal() 在 redisAsyncFree 前已置空 async_ctx_，
    // 此时 hiredis 释放回调里的 ac 与当前上下文不一致，直接忽略。
    if (ac != async_ctx_)
        return;

    LOG_WARN("Redis disconnected: {}:{}", config_.host, config_.port);
    SetConnectedState(false);
    ctx_alive_.store(false);
    ++io_epoch_;

    // 统一由 descriptor_ 关闭底层句柄：先置无效，避免 hiredis 释放时二次 close。
    const_cast<redisAsyncContext*>(ac)->c.fd = REDIS_INVALID_FD;
    async_ctx_ = nullptr;
    read_requested_    = false;
    write_requested_   = false;
    read_in_progress_  = false;
    write_in_progress_ = false;
    {
        Asio::error_code ec;
        descriptor_.close(ec);
    }

    if (connect_state_)
    {
        auto chain = connect_state_;
        CompleteConnectChain(chain, false, false);
    }
    connect_state_.reset();

    // 断线时尚未收到回包的挂起命令统一报错，避免调用方永久等待
    auto cbs = std::move(pending_cbs_);
    pending_cbs_.clear();
    for (auto& kv : cbs)
    {
        if (kv.second)
            kv.second(RedisValue::MakeError("connection closed"));
    }

    MaybeScheduleReconnectOnIo();
}

void RedisConnection::OnConnectStep(const std::shared_ptr<ConnectChain>& chain,
                                     RedisValue v)
{
    if (chain->done.load())
        return;

    LOG_DEBUG("[Redis] handshake step {}", chain->step);

    switch (chain->step)
    {
    case 0: // AUTH（配置了密码时）
        if (!config_.password.empty())
        {
            PostCommand({"AUTH", config_.password}, [chain, this](RedisValue r) {
                if (r.is_error())
                {
                    LOG_ERROR("Redis AUTH failed: {}", r.err().message);
                    CompleteConnectChain(chain, false);
                    return;
                }
                chain->step = 1;
                OnConnectStep(chain, std::move(r));
            });
        }
        else
        {
            chain->step = 1;
            OnConnectStep(chain, std::move(v));
        }
        break;

    case 1: // 步骤 1：PING 探测
        PostCommand({"PING"}, [chain, this](RedisValue r) {
            if (r.is_error())
            {
                CompleteConnectChain(chain, false);
                return;
            }
            chain->step = 2;
            OnConnectStep(chain, std::move(r));
        });
        break;

    case 2: // HELLO 3（RESP3，失败回退 RESP2）
        PostCommand({"HELLO", "3"}, [chain, this](RedisValue r) {
            chain->step = 3;
            OnConnectStep(chain, std::move(r));
        });
        break;

    case 3:
        if (config_.db_index > 0)
        {
            PostCommand({"SELECT", std::to_string(config_.db_index)},
                        [chain, this](RedisValue r) {
                            if (r.is_error())
                            {
                                CompleteConnectChain(chain, false);
                                return;
                            }
                            CompleteConnectChain(chain, true);
                        });
        }
        else
        {
            CompleteConnectChain(chain, true);
        }
        break;

    default:
        CompleteConnectChain(chain, true);
        break;
    }
}
