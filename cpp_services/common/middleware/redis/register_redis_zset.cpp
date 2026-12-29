module;

#include <source_location>
#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <sol/sol.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <optional>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
// Sorted Set 与 Key 管理异步命令注册。

void RegisterRedisZSet(sol::table& redis)
{
    // ── Sorted Set 异步 ──

    /// redis.AsyncZAdd(key, score, member, callback(err, n))
    redis["AsyncZAdd"] = [](const std::string& key, double score,
                            const std::string& member, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZAdd(key, score, member, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRange(key, start, stop, with_scores, callback(err, {val, ...}))
    redis["AsyncZRange"] = [](const std::string& key, int64_t start, int64_t stop,
                              bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRange(key, start, stop, with_scores,
                       [bridge](RedisError ec, std::vector<std::string> val) {
                           bridge->PostCbStrVec(std::move(ec), std::move(val));
                       });
    };

    /// redis.AsyncZRevRange(key, start, stop, with_scores, callback(err, {val, ...}))
    redis["AsyncZRevRange"] = [](const std::string& key, int64_t start, int64_t stop,
                                 bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRevRange(key, start, stop, with_scores,
                          [bridge](RedisError ec, std::vector<std::string> val) {
                              bridge->PostCbStrVec(std::move(ec), std::move(val));
                          });
    };

    /// redis.AsyncZCard(key, callback(err, count))
    redis["AsyncZCard"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZCard(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRem(key, member, callback(err, n))
    redis["AsyncZRem"] = [](const std::string& key, const std::string& member,
                            sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRem(key, member, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZScore(key, member, callback(err, score))
    redis["AsyncZScore"] = [](const std::string& key, const std::string& member,
                              sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZScore(key, member, [bridge](RedisError ec, double score) {
            bridge->PostCbDouble(std::move(ec), score);
        });
    };

    /// redis.AsyncZRank(key, member, callback(err, rank))
    redis["AsyncZRank"] = [](const std::string& key, const std::string& member,
                             sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRank(key, member, [bridge](RedisError ec, int64_t rank) {
            bridge->PostCb(std::move(ec), rank);
        });
    };

    /// redis.AsyncZRevRank(key, member, callback(err, rank))
    redis["AsyncZRevRank"] = [](const std::string& key, const std::string& member,
                                sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRevRank(key, member, [bridge](RedisError ec, int64_t rank) {
            bridge->PostCb(std::move(ec), rank);
        });
    };

    /// redis.AsyncZCount(key, min, max, callback(err, count))
    redis["AsyncZCount"] = [](const std::string& key, double min, double max,
                              sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZCount(key, min, max, [bridge](RedisError ec, int64_t count) {
            bridge->PostCb(std::move(ec), count);
        });
    };

    /// redis.AsyncZIncrBy(key, member, delta, callback(err, new_score))
    redis["AsyncZIncrBy"] = [](const std::string& key, const std::string& member,
                               double delta, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZIncrBy(key, member, delta, [bridge](RedisError ec, double score) {
            bridge->PostCbDouble(std::move(ec), score);
        });
    };

    /// redis.AsyncZRangeByScore(key, min, max, with_scores, callback(err, {val, ...}))
    redis["AsyncZRangeByScore"] = [](const std::string& key, double min, double max,
                                     bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRangeByScore(key, min, max, with_scores,
                              [bridge](RedisError ec, std::vector<std::string> val) {
                                  bridge->PostCbStrVec(std::move(ec), std::move(val));
                              });
    };

    /// redis.AsyncZRevRangeByScore(key, min, max, with_scores, callback(err, {val, ...}))
    redis["AsyncZRevRangeByScore"] = [](const std::string& key, double min, double max,
                                        bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRevRangeByScore(key, min, max, with_scores,
                                 [bridge](RedisError ec, std::vector<std::string> val) {
                                     bridge->PostCbStrVec(std::move(ec), std::move(val));
                                 });
    };

    /// redis.AsyncZRemRangeByRank(key, start, stop, callback(err, n))
    redis["AsyncZRemRangeByRank"] = [](const std::string& key, int64_t start, int64_t stop,
                                       sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRemRangeByRank(key, start, stop, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRemRangeByScore(key, min, max, callback(err, n))
    redis["AsyncZRemRangeByScore"] = [](const std::string& key, double min, double max,
                                        sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRemRangeByScore(key, min, max, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRangeWithScores(key, start, stop, callback(err, {{member, score}, ...}))
    redis["AsyncZRangeWithScores"] = [](const std::string& key, int64_t start, int64_t stop,
                                        sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRangeWithScores(key, start, stop,
                                 [bridge](RedisError ec,
                                          std::vector<std::pair<std::string, double>> pairs) {
                                     bridge->PostCbPairs(std::move(ec), std::move(pairs));
                                 });
    };

    /// redis.AsyncZRevRangeWithScores(key, start, stop, callback(err, {{member, score}, ...}))
    redis["AsyncZRevRangeWithScores"] = [](const std::string& key, int64_t start, int64_t stop,
                                           sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncZRevRangeWithScores(key, start, stop,
                                    [bridge](RedisError ec,
                                             std::vector<std::pair<std::string, double>> pairs) {
                                        bridge->PostCbPairs(std::move(ec), std::move(pairs));
                                    });
    };
}

void RegisterRedisKey(sol::table& redis)
{
    // ── Key 管理异步 ──

    /// redis.AsyncExpire(key, seconds, callback(err))
    redis["AsyncExpire"] = [](const std::string& key, int64_t seconds, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncExpire(key, seconds, [bridge](RedisError ec, bool) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncTTL(key, callback(err, ttl))
    redis["AsyncTTL"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncTTL(key, [bridge](RedisError ec, int64_t ttl) {
            bridge->PostCb(std::move(ec), ttl);
        });
    };

    /// redis.AsyncPing(callback(err, ok))
    redis["AsyncPing"] = [](sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        gb::log::Info(std::source_location::current(), "[AsyncPing] entered: c={} w={}", static_cast<void*>(c), static_cast<void*>(w.get()));
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncPing([bridge](RedisError ec, bool ok) {
            gb::log::Info(std::source_location::current(), "[AsyncPing] callback fired, ec={} ok={}", ec ? ec.message : "none", ok);
            bridge->PostCbBool(std::move(ec), ok);
        });
    };
}
