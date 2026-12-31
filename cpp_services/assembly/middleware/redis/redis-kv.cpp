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
import gb.runtime.redis;
import gb.runtime.worker;
import gb.script.core;
// 连接与 KV/Hash/List 异步命令注册。
// ═══════════════════════════════════════════════════════════════════════
    // 异步回调接口
    //
    // 所有回调签名: callback(err, [val...])
    //   err = "" 表示成功，非空为错误描述
    //   回调在发起调用的 Worker 线程上执行
// ═══════════════════════════════════════════════════════════════════════


void RegisterRedisConnection(sol::table& redis)
{
    // ── 连接 ──────────────────────────────────────────────────────────────

    /// redis.Connect({host="...", port=6379, password="", db=0,
    ///                 pool_size=4, timeout=5000})
    /// @return boolean 是否连接成功（第一次调用后忽略后续参数）
    redis["Connect"] = [](sol::table cfg) -> bool {
        // 服务器进程已由 assembly 按 config.yml 初始化进程级 RedisRuntime：直接复用，无需重复建池。
        auto& runtime = gb::RedisRuntime::Instance();
        if (runtime.IsInitialized())
            return runtime.IsHealthy();
        RedisConfig config;
        std::string err;
        if (!ParseConfig(cfg, config, err))
        {
            gb::log::Error(std::source_location::current(), "redis.Connect config invalid: {}", err);
            return false;
        }
        EnsureRedisIoThread();
        bool        ok = false;
        std::call_once(GetRedisInitFlag(), [&]() {
            ok = GetRedisPool().Init(config);
        });
        if (!ok)
            ok = GetRedisPool().IsHealthy();
        return ok;
    };

    /// redis.IsHealthy() → boolean
    redis["IsHealthy"] = []() -> bool {
        auto& runtime = gb::RedisRuntime::Instance();
        if (runtime.IsInitialized())
            return runtime.IsHealthy();
        return GetRedisPool().IsHealthy();
    };
}

void RegisterRedisKv(sol::table& redis)
{
    // ── KV 异步 ──

    /// redis.AsyncSet(key, value, callback(err))
    redis["AsyncSet"] = [](const std::string& key, const std::string& value,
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
        c->AsyncSet(key, value, [bridge](RedisError ec) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncSetEx(key, value, ttl, callback(err))
    redis["AsyncSetEx"] = [](const std::string& key, const std::string& value,
                             int64_t ttl, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncSetEx(key, value, ttl, [bridge](RedisError ec) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncGet(key, callback(err, val))
    redis["AsyncGet"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncGet(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncDel(key, callback(err, n))
    redis["AsyncDel"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncDel(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncExists(key, callback(err, exists))
    redis["AsyncExists"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncExists(key, [bridge](RedisError ec, bool exists) {
            bridge->PostCbBool(std::move(ec), exists);
        });
    };

    /// redis.AsyncIncr(key, callback(err, new_val))
    redis["AsyncIncr"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncIncr(key, [bridge](RedisError ec, int64_t val) {
            bridge->PostCb(std::move(ec), val);
        });
    };

    /// redis.AsyncIncrBy(key, delta, callback(err, new_val))
    redis["AsyncIncrBy"] = [](const std::string& key, int64_t delta, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncIncrBy(key, delta, [bridge](RedisError ec, int64_t val) {
            bridge->PostCb(std::move(ec), val);
        });
    };
}

void RegisterRedisHash(sol::table& redis)
{
    // ── Hash 异步 ──

    /// redis.AsyncHSet(key, field, value, callback(err, n))
    redis["AsyncHSet"] = [](const std::string& key, const std::string& field,
                            const std::string& value, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncHSet(key, field, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncHGet(key, field, callback(err, val))
    redis["AsyncHGet"] = [](const std::string& key, const std::string& field,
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
        c->AsyncHGet(key, field, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHDel(key, field, callback(err, n))
    redis["AsyncHDel"] = [](const std::string& key, const std::string& field,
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
        c->AsyncHDel(key, field, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncHKeys(key, callback(err, {key, ...}))
    redis["AsyncHKeys"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncHKeys(key, [bridge](RedisError ec, std::vector<std::string> val) {
            bridge->PostCbStrVec(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHVals(key, callback(err, {val, ...}))
    redis["AsyncHVals"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncHVals(key, [bridge](RedisError ec, std::vector<std::string> val) {
            bridge->PostCbStrVec(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHLen(key, callback(err, n))
    redis["AsyncHLen"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncHLen(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };
}

void RegisterRedisList(sol::table& redis)
{
    // ── List 异步 ──

    /// redis.AsyncLPush(key, value, callback(err, len))
    redis["AsyncLPush"] = [](const std::string& key, const std::string& value,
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
        c->AsyncLPush(key, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncRPush(key, value, callback(err, len))
    redis["AsyncRPush"] = [](const std::string& key, const std::string& value,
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
        c->AsyncRPush(key, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncLPop(key, callback(err, val))
    redis["AsyncLPop"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncLPop(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncRPop(key, callback(err, val))
    redis["AsyncRPop"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncRPop(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncLLen(key, callback(err, len))
    redis["AsyncLLen"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c)
        {
            bridge->PostError("not connected");
            return;
        }
        c->AsyncLLen(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };
}
