module;
#include <async_simple/coro/FutureAwaiter.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>

#include <string>
#include <vector>
#include <functional>
#include <utility>
#include <cstdint>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <atomic>
#include <cmath>
#include <unordered_map>
#include <mutex>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 协程接口：回调到 Lazy<T> 的桥接 + 各 CoXxx 命令。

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
