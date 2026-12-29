module;
#include <source_location>
#include <async_simple/coro/FutureAwaiter.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>

#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 异步回调命令：RESP 值转换辅助 + KV/Hash/List/ZSet/Key/泛型命令。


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
        gb::log::Error(std::source_location::current(), "Redis parse double failed: \"{}\"", s);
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
        gb::log::Error(std::source_location::current(), "Redis parse int failed: \"{}\"", s);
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
