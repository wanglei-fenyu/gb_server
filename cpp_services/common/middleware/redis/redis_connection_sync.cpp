module;
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <atomic>
#include <cmath>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.net.base;
// 同步阻塞接口：在非 Worker 线程上等待异步结果（仅供离线工具 / 启动脚本 / 单测）。


namespace
{

template <typename T>
struct SyncWaitState
{
    std::mutex              m;
    std::condition_variable cv;
    bool                    done{false};
    RedisError              err;
    T                       value{};
};

/// 调用异步接口并阻塞等待回调；回调只取第一次结果。
/// 调用方必须是连接所属 IO 线程之外的线程（IO 线程上调用直接返回错误），
/// 且连接需处于已连接状态；等待上限 max(1000, timeout_ms + 2000) 毫秒。
template <typename T, typename Invoke>
std::pair<RedisError, T> SyncWait(Asio::io_context& io, bool connected, int timeout_ms,
                                  Invoke&& invoke)
{
    if (io.get_executor().running_in_this_thread())
        return {RedisError{-1, "redis sync API must not be called from redis io thread"}, T{}};
    if (!connected)
        return {RedisError{-1, "not connected"}, T{}};
    if (io.stopped())
        return {RedisError{-1, "redis io_context stopped"}, T{}};

    auto st = std::make_shared<SyncWaitState<T>>();
    auto cb = [st](RedisError err, T val) {
        std::lock_guard<std::mutex> lk(st->m);
        if (st->done)
            return;
        st->err   = std::move(err);
        st->value = std::move(val);
        st->done  = true;
        st->cv.notify_one();
    };
    invoke(std::move(cb));

    std::unique_lock<std::mutex> lk(st->m);
    const auto wait_ms = std::chrono::milliseconds(std::max(1000, timeout_ms + 2000));
    if (!st->cv.wait_for(lk, wait_ms, [&st]() { return st->done; }))
        return {RedisError{-1, "redis sync wait timeout"}, T{}};
    return {std::move(st->err), std::move(st->value)};
}

} // namespace

// ════════════════════════════════════════════════════════════════════════
// KV — 同步接口
// ════════════════════════════════════════════════════════════════════════

RedisError RedisConnection::SyncSet(std::string key, std::string value)
{
    return SyncWait<bool>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), value = std::move(value)](
            std::function<void(RedisError, bool)> cb) mutable {
            AsyncSet(std::move(key), std::move(value),
                     [cb = std::move(cb)](RedisError err) mutable {
                         cb(std::move(err), true);
                     });
        }).first;
}

RedisError RedisConnection::SyncSetEx(std::string key, std::string value, int64_t ttl_seconds)
{
    return SyncWait<bool>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), value = std::move(value), ttl_seconds](
            std::function<void(RedisError, bool)> cb) mutable {
            AsyncSetEx(std::move(key), std::move(value), ttl_seconds,
                       [cb = std::move(cb)](RedisError err) mutable {
                           cb(std::move(err), true);
                       });
        }).first;
}

std::pair<RedisError, std::string> RedisConnection::SyncGet(std::string key)
{
    return SyncWait<std::string>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, std::string)> cb) mutable {
            AsyncGet(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncDel(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncDel(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, bool> RedisConnection::SyncExists(std::string key)
{
    return SyncWait<bool>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, bool)> cb) mutable {
            AsyncExists(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncIncr(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncIncr(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncIncrBy(std::string key, int64_t delta)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), delta](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncIncrBy(std::move(key), delta, std::move(cb));
        });
}

// ════════════════════════════════════════════════════════════════════════
// Hash — 同步接口
// ════════════════════════════════════════════════════════════════════════

std::pair<RedisError, int64_t> RedisConnection::SyncHSet(std::string key, std::string field,
                                                         std::string value)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), field = std::move(field), value = std::move(value)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncHSet(std::move(key), std::move(field), std::move(value), std::move(cb));
        });
}

std::pair<RedisError, std::string> RedisConnection::SyncHGet(std::string key, std::string field)
{
    return SyncWait<std::string>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), field = std::move(field)](
            std::function<void(RedisError, std::string)> cb) mutable {
            AsyncHGet(std::move(key), std::move(field), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncHDel(std::string key, std::string field)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), field = std::move(field)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncHDel(std::move(key), std::move(field), std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncHKeys(std::string key)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, Vec)> cb) mutable {
            AsyncHKeys(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncHVals(std::string key)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, Vec)> cb) mutable {
            AsyncHVals(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncHLen(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncHLen(std::move(key), std::move(cb));
        });
}

// ════════════════════════════════════════════════════════════════════════
// List — 同步接口
// ════════════════════════════════════════════════════════════════════════

std::pair<RedisError, int64_t> RedisConnection::SyncLPush(std::string key, std::string value)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), value = std::move(value)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncLPush(std::move(key), std::move(value), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncRPush(std::string key, std::string value)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), value = std::move(value)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncRPush(std::move(key), std::move(value), std::move(cb));
        });
}

std::pair<RedisError, std::string> RedisConnection::SyncLPop(std::string key)
{
    return SyncWait<std::string>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, std::string)> cb) mutable {
            AsyncLPop(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, std::string> RedisConnection::SyncRPop(std::string key)
{
    return SyncWait<std::string>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, std::string)> cb) mutable {
            AsyncRPop(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncLLen(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncLLen(std::move(key), std::move(cb));
        });
}

// ════════════════════════════════════════════════════════════════════════
// Sorted Set — 同步接口
// ════════════════════════════════════════════════════════════════════════

std::pair<RedisError, int64_t> RedisConnection::SyncZAdd(std::string key, double score,
                                                         std::string member)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), score, member = std::move(member)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZAdd(std::move(key), score, std::move(member), std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncZRange(
    std::string key, int64_t start, int64_t stop, bool with_scores)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), start, stop, with_scores](
            std::function<void(RedisError, Vec)> cb) mutable {
            AsyncZRange(std::move(key), start, stop, with_scores, std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncZRevRange(
    std::string key, int64_t start, int64_t stop, bool with_scores)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), start, stop, with_scores](
            std::function<void(RedisError, Vec)> cb) mutable {
            AsyncZRevRange(std::move(key), start, stop, with_scores, std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZCard(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZCard(std::move(key), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZRem(std::string key, std::string member)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), member = std::move(member)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZRem(std::move(key), std::move(member), std::move(cb));
        });
}

std::pair<RedisError, double> RedisConnection::SyncZScore(std::string key, std::string member)
{
    return SyncWait<double>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), member = std::move(member)](
            std::function<void(RedisError, double)> cb) mutable {
            AsyncZScore(std::move(key), std::move(member), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZRank(std::string key, std::string member)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), member = std::move(member)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZRank(std::move(key), std::move(member), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZRevRank(std::string key, std::string member)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), member = std::move(member)](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZRevRank(std::move(key), std::move(member), std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZCount(std::string key, double min, double max)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), min, max](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZCount(std::move(key), min, max, std::move(cb));
        });
}

std::pair<RedisError, double> RedisConnection::SyncZIncrBy(std::string key, std::string member,
                                                           double delta)
{
    return SyncWait<double>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), member = std::move(member), delta](
            std::function<void(RedisError, double)> cb) mutable {
            AsyncZIncrBy(std::move(key), std::move(member), delta, std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncZRangeByScore(
    std::string key, double min, double max, bool with_scores)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), min, max, with_scores](
            std::function<void(RedisError, Vec)> cb) mutable {
            AsyncZRangeByScore(std::move(key), min, max, with_scores, std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::string>> RedisConnection::SyncZRevRangeByScore(
    std::string key, double min, double max, bool with_scores)
{
    using Vec = std::vector<std::string>;
    return SyncWait<Vec>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), min, max, with_scores](
            std::function<void(RedisError, Vec)> cb) mutable {
            AsyncZRevRangeByScore(std::move(key), min, max, with_scores, std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZRemRangeByRank(std::string key, int64_t start,
                                                                    int64_t stop)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), start, stop](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZRemRangeByRank(std::move(key), start, stop, std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncZRemRangeByScore(std::string key, double min,
                                                                     double max)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), min, max](
            std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncZRemRangeByScore(std::move(key), min, max, std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::pair<std::string, double>>>
RedisConnection::SyncZRangeWithScores(std::string key, int64_t start, int64_t stop)
{
    using Pairs = std::vector<std::pair<std::string, double>>;
    return SyncWait<Pairs>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), start, stop](std::function<void(RedisError, Pairs)> cb) mutable {
            AsyncZRangeWithScores(std::move(key), start, stop, std::move(cb));
        });
}

std::pair<RedisError, std::vector<std::pair<std::string, double>>>
RedisConnection::SyncZRevRangeWithScores(std::string key, int64_t start, int64_t stop)
{
    using Pairs = std::vector<std::pair<std::string, double>>;
    return SyncWait<Pairs>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), start, stop](std::function<void(RedisError, Pairs)> cb) mutable {
            AsyncZRevRangeWithScores(std::move(key), start, stop, std::move(cb));
        });
}

// ════════════════════════════════════════════════════════════════════════
// Key 管理 — 同步接口
// ════════════════════════════════════════════════════════════════════════

std::pair<RedisError, bool> RedisConnection::SyncExpire(std::string key, int64_t seconds)
{
    return SyncWait<bool>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key), seconds](
            std::function<void(RedisError, bool)> cb) mutable {
            AsyncExpire(std::move(key), seconds, std::move(cb));
        });
}

std::pair<RedisError, int64_t> RedisConnection::SyncTTL(std::string key)
{
    return SyncWait<int64_t>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, key = std::move(key)](std::function<void(RedisError, int64_t)> cb) mutable {
            AsyncTTL(std::move(key), std::move(cb));
        });
}

RedisError RedisConnection::SyncPing()
{
    return SyncWait<bool>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this](std::function<void(RedisError, bool)> cb) mutable {
            AsyncPing(std::move(cb));
        }).first;
}

// ════════════════════════════════════════════════════════════════════════
// 泛型命令 — 同步接口
// ════════════════════════════════════════════════════════════════════════

std::pair<RedisError, RedisValue> RedisConnection::SyncCall(
    const std::string& cmd, const std::vector<std::string>& args)
{
    using Val = RedisValue;
    return SyncWait<Val>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, cmd, args](std::function<void(RedisError, Val)> cb) mutable {
            AsyncCall(cmd, args, std::move(cb));
        });
}

std::pair<RedisError, RedisValue> RedisConnection::SyncEval(
    const std::string& script, const std::vector<std::string>& keys,
    const std::vector<std::string>& args)
{
    using Val = RedisValue;
    return SyncWait<Val>(
        io_ctx_, connected_.load(), config_.timeout_ms,
        [this, script, keys, args](std::function<void(RedisError, Val)> cb) mutable {
            AsyncEval(script, keys, args, std::move(cb));
        });
}
