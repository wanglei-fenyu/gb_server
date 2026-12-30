module;

#include <source_location>
#include <string>
#include <vector>
#include <utility>
#include <cstddef>
#include <sol/sol.hpp>
#include <lua.hpp>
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
// 泛型异步命令（AsyncCall/AsyncEval）与 Lua 协程桥接（Await）注册。

void RegisterRedisGeneric(sol::table& redis)
{
    // ═══════════════════════════════════════════════════════════════════════
    // 泛型异步命令 — redis.AsyncCall / redis.AsyncEval
    //
    // 异步执行任意 Redis 原生命令，自动将 RESP3 响应转换为 Lua 类型。
    // ═══════════════════════════════════════════════════════════════════════

    /// redis.AsyncCall(command, ..., callback(err, result))
    ///
    /// 异步执行任意 Redis 命令。参数自动转为 string。
    /// callback 在发起调用的 Worker 线程上执行。
    ///
    /// @usage
    ///   redis.AsyncCall("SET", "k", "v", function(err, val) end)
    ///   redis.AsyncCall("GET", "k", function(err, val) end)
    redis["AsyncCall"] = [](sol::this_state s, const std::string& cmd,
                            sol::variadic_args args) {
        // 最后一个参数是 callback
        if (args.size() == 0) return;
        sol::main_function cb = args[args.size() - 1].as<sol::main_function>();

        std::vector<std::string> str_args;
        str_args.reserve(args.size() - 1);
        for (size_t i = 0; i < args.size() - 1; i++)
            str_args.push_back(args[i].as<std::string>());

        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) {
            gb::log::Error(std::source_location::current(), "[Redis] AsyncCall: no current worker");
            return;
        }
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c) {
            bridge->PostError("not connected");
            return;
        }

        c->AsyncCall(cmd, str_args,
                     [bridge](RedisError ec, RedisConnection::GenericResponse resp) {
                         bridge->PostCbGeneric(std::move(ec), std::move(resp));
                     });
    };

    /// redis.AsyncEval(script, keys, args, callback(err, result))
    ///
    /// 异步在 Redis 服务端执行 Lua 脚本。
    ///
    /// @param script Lua 脚本源码
    /// @param keys   KEYS 表 (table of strings)
    /// @param args   ARGV 表 (table of strings)
    redis["AsyncEval"] = [](sol::this_state s, const std::string& script,
                            sol::table keys, sol::table args, sol::main_function cb) {
        auto to_str_vec = [](sol::table t) -> std::vector<std::string> {
            std::vector<std::string> v;
            for (auto& [k, val] : t)
            {
                if (val.is<std::string>())
                    v.push_back(val.as<std::string>());
                else if (val.is<const char*>())
                    v.push_back(val.as<const char*>());
            }
            return v;
        };

        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) {
            gb::log::Error(std::source_location::current(), "[Redis] AsyncEval: no current worker");
            return;
        }
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        if (!c) {
            bridge->PostError("not connected");
            return;
        }

        c->AsyncEval(script, to_str_vec(keys), to_str_vec(args),
                     [bridge](RedisError ec, RedisConnection::GenericResponse resp) {
                         bridge->PostCbGeneric(std::move(ec), std::move(resp));
                     });
    };
}

void RegisterRedisAwait(sol::table& redis)
{
    // ═══════════════════════════════════════════════════════════════════════
    // Lua 协程桥接 — redis.Await(method, ...)
    //
    // 允许在 Lua 协程中以同步风格写异步代码：
    //
    //   local co = coroutine.create(function()
    //       local err, val = redis.Await("Get", "mykey")
    //       log.Info("Got: " .. val)
    //   end)
    //   coroutine.resume(co)
    //
    // 原理：Await 调用对应的 AsyncXxx 方法，传入一个回调；
    // 回调保存结果并 coroutine.resume 恢复协程；
    // Await 调用 coroutine.yield 挂起等待。
    // ═══════════════════════════════════════════════════════════════════════

    lua_State* L = redis.lua_state();
    if (luaL_dostring(L, R"(
        if not redis.Await then
            function redis.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("redis.Await() must be called from a coroutine")
                end

                local args = table.pack(...)
                local results = nil
                local yielded = false

                local function cb(...)
                    results = table.pack(...)
                    if yielded then
                        local ok, err = coroutine.resume(co)
                        if not ok then
                            error("[redis.Await] resume failed: " .. tostring(err))
                        end
                    end
                end

                args[args.n + 1] = cb
                local async_fn = redis["Async" .. method]
                if not async_fn then
                    error("Unknown async method: redis.Async" .. tostring(method))
                end
                async_fn(table.unpack(args, 1, args.n + 1))

                if results == nil then
                    yielded = true
                    coroutine.yield()
                    yielded = false
                end

                return table.unpack(results, 1, results.n)
            end
        end

        -- 语法糖：为每个已有 Async<Name> 生成 redis.Sync<Name>(...)
        -- 等价于 redis.Await("<Name>", ...)，必须在协程内调用。
        if not redis.SyncGet then
            local suffixes = {}
            for name, fn in pairs(redis) do
                if type(name) == "string" and type(fn) == "function"
                   and name:sub(1, 5) == "Async" then
                    suffixes[#suffixes + 1] = name:sub(6)
                end
            end
            for _, suffix in ipairs(suffixes) do
                local method = suffix
                local key = "Sync" .. suffix
                if redis[key] == nil then
                    redis[key] = function(...)
                        return redis.Await(method, ...)
                    end
                end
            end
        end
    )") != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        gb::log::Error(std::source_location::current(), "[Redis] failed to register redis.Await / Sync sugar: {}",
                  msg ? msg : "unknown");
        lua_pop(L, 1);
    }
}
