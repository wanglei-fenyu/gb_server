// 泛型异步命令（AsyncCall/AsyncEval）与 Lua 协程桥接（Await）注册。
#include "register_redis_internal.h"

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
        if (!c || !w) return;

        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        c->AsyncCall(cmd, str_args, [w, cb_ptr](RedisError ec,
                                                 RedisConnection::GenericResponse resp) {
            w->Post([cb_ptr, ec, resp = std::move(resp)]() mutable {
                if (!cb_ptr->valid()) return;
                lua_State* L = cb_ptr->lua_state();
                if (ec)
                    (*cb_ptr)(ec.message, sol::lua_nil);
                else
                    (*cb_ptr)("", RedisValueToLua(L, resp));
            });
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
        if (!c || !w) return;

        auto cb_ptr = std::make_shared<sol::main_function>(std::move(cb));
        c->AsyncEval(script, to_str_vec(keys), to_str_vec(args),
                     [w, cb_ptr](RedisError ec,
                                  RedisConnection::GenericResponse resp) {
            w->Post([cb_ptr, ec, resp = std::move(resp)]() mutable {
                if (!cb_ptr->valid()) return;
                lua_State* L = cb_ptr->lua_state();
                if (ec)
                    (*cb_ptr)(ec.message, sol::lua_nil);
                else
                    (*cb_ptr)("", RedisValueToLua(L, resp));
            });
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
    luaL_dostring(L, R"(
        if not redis.Await then
            function redis.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("redis.Await() must be called from a coroutine")
                end

                local args = { ... }
                local results = nil
                local yielded = false

                local function cb(...)
                    results = { ... }
                    log.Info("[Await] cb called, yielded=" .. tostring(yielded) ..
                             " nresults=" .. #results)
                    if yielded then
                        log.Info("[Await] resuming co=" .. tostring(co))
                        local ok, err = coroutine.resume(co)
                        log.Info("[Await] resume returned: ok=" .. tostring(ok) ..
                                 " err=" .. tostring(err))
                        if not ok then
                            error("[Await] resume FAILED: " .. tostring(err))
                        end
                    end
                end

                args[#args + 1] = cb
                local async_fn = redis["Async" .. method]
                if not async_fn then
                    error("Unknown async method: redis.Async" .. method)
                end

                async_fn(table.unpack(args))

                if results == nil then
                    yielded = true
                    coroutine.yield()
                    yielded = false
                end

                return table.unpack(results)
            end
        end
    )");
}
