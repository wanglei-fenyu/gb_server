// ============================================================================
// gb.assembly.middleware : redis — register_redis/CloseRedisPool、命令组注册入口与 LuaCbBridge
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
#include <utility>
#include <vector>
#include <source_location>
#include <memory>
#include <string>
#include <mutex>
#include <sol/sol.hpp>

export module gb.assembly.middleware : redis;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
export {
/// 注册 Redis Lua API（在 _lua_() 中调用）。
///
/// 注册后 Lua 侧可使用全局 redis 表的异步 API：
/// @code
///   redis.Connect({host="127.0.0.1", port=6379})  -- 同步初始化连接池
///
///   -- 异步回调方式：
///   redis.AsyncSet("key", "value", function(err)
///       redis.AsyncGet("key", function(err2, val)
///           log.Info("got: " .. val)
///       end)
///   end)
///
///   -- 或使用 Lua 协程桥接：
///   local co = coroutine.create(function()
///       local err = redis.Await("Set", "key", "value")
///       local err2, val = redis.Await("Get", "key")
///       -- 语法糖等价写法：local err2, val = redis.SyncGet("key")
///       log.Info(val)
///   end)
///   coroutine.resume(co)
/// @endcode
/// 所有异步回调约定：callback(err, ...)，err="" 表示成功。
/// 未建连 / 参数非法时也会回调错误，避免协程 Await 永久挂起。
void register_redis(std::shared_ptr<Script>& scriptPtr);

/// 在受控关闭阶段静默 Redis 连接池（断开连接、取消重连/定时器，保留连接对象）。
/// 应在共享 IO 线程停止前调用；连接对象随进程退出回收。
void CloseRedisPool();

// Redis Lua API 注册内部共享声明（仅 register_redis*.cpp 使用，不对外暴露）。

// 全局 IO 上下文 / 连接池 / 配置解析 / 回调桥（实现见 register_redis_helpers.cpp）
RedisConnectionPool& GetRedisPool();
void                EnsureRedisIoThread();
std::once_flag&     GetRedisInitFlag();
bool                ParseConfig(const sol::table& cfg, RedisConfig& config, std::string& err);
RedisConnection*    GetConn();
sol::object         RedisValueToLua(lua_State* L, const RedisValue& v);

// ═════════════════════════════════════════════════════════════════════════════
// 辅助：将 Worker 线程回调桥接到 Worker 队列
// ═════════════════════════════════════════════════════════════════════════════

/// Lua 异步回调包装。
/// 在 IO 线程上收到回调，通过 Worker::Post 桥接到目标 Worker 线程。
///
/// ⚠️ 关键：sol::function 在协程上下文创建时会引用协程的 lua_State，
/// 导致后续 (*cb_)(args) 在协程栈上执行（而非主线程），
/// 从而与 coroutine.yield/resume 产生死锁。
/// 因此统一使用 sol::main_function —— 构造时把 lua_State 归一化到主线程
/// （registry 引用全局有效），回调始终在主 Lua 状态上安全执行。
class LuaCbBridge
{
public:
    /// 创建回调桥。shared_ptr 捕获 Worker 和 Lua function。
    static auto Create(gb::WorkerPtr w, sol::main_function cb)
        -> std::shared_ptr<LuaCbBridge>
    {
        auto b        = std::make_shared<LuaCbBridge>();
        b->cb_        = std::make_shared<sol::main_function>(std::move(cb));
        b->worker_    = std::move(w);
        return b;
    }

    /// 错误回调：未建连 / 参数非法等场景也要回调，避免 Await 永久挂起。
    /// 与其它回调一样投回发起 Worker 线程执行，第二个返回值为 nil。
    void PostError(const std::string& msg)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, msg]() {
            if (!cb_ptr->valid()) return;
            auto result = (*cb_ptr)(msg, sol::lua_nil);
            if (!result.valid())
            {
                sol::error err = result;
                gb::log::Error(std::source_location::current(), "[PostError] callback LUA ERROR: {}", err.what());
            }
        });
    }

    /// 无值回调: 仅传递 ec。
    void PostCb(RedisError ec)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec]() {
            if (cb_ptr->valid())
                (*cb_ptr)(ec ? ec.message : "");
        });
    }

    /// 有值回调: 传递 ec + 值。
    template <typename T>
    void PostCb(RedisError ec, T val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec)
                    (*cb_ptr)(ec.message, std::move(val));
                else
                    (*cb_ptr)("", std::move(val));
            }
        });
    }

    /// 字符串回调。
    void PostCbStr(RedisError ec, std::string val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, "");
                else    (*cb_ptr)("", std::move(val));
            }
        });
    }

    /// 布尔回调。
    void PostCbBool(RedisError ec, bool val)
    {
        auto w = worker_.lock();
        if (!w) { gb::log::Warn(std::source_location::current(), "[PostCbBool] worker expired"); return; }
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val]() {
            if (cb_ptr->valid())
            {
                sol::protected_function_result result;
                if (ec)
                    result = (*cb_ptr)(ec.message, val);
                else
                    result = (*cb_ptr)("", val);
                if (!result.valid())
                {
                    sol::error err = result;
                    gb::log::Error(std::source_location::current(), "[PostCbBool] callback LUA ERROR: {}", err.what());
                }
            }
        });
    }

    /// 向量回调。
    void PostCbStrVec(RedisError ec, std::vector<std::string> val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val = std::move(val)]() mutable {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, sol::nil);
                else    (*cb_ptr)("", sol::as_table(std::move(val)));
            }
        });
    }

    /// 双精度回调。
    void PostCbDouble(RedisError ec, double val)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, val]() {
            if (cb_ptr->valid())
            {
                if (ec) (*cb_ptr)(ec.message, -1.0);
                else    (*cb_ptr)("", val);
            }
        });
    }

    /// 配对回调（member+score pairs → Lua table of {member, score}）。
    void PostCbPairs(RedisError ec,
                     std::vector<std::pair<std::string, double>> pairs)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, pairs = std::move(pairs)]() mutable {
            if (!cb_ptr->valid()) return;
            if (ec)
            {
                (*cb_ptr)(ec.message, sol::nil);
                return;
            }
            lua_State* L = cb_ptr->lua_state();
            sol::state_view lua(L);
            sol::table t = lua.create_table();
            for (size_t i = 0; i < pairs.size(); i++)
            {
                sol::table entry = lua.create_table();
                entry["member"] = std::move(pairs[i].first);
                entry["score"]  = pairs[i].second;
                t[i + 1] = std::move(entry);
            }
            (*cb_ptr)("", std::move(t));
        });
    }

    /// 泛型回调（GenericResponse → Lua）。
    void PostCbGeneric(RedisError ec,
                       RedisConnection::GenericResponse resp)
    {
        auto w = worker_.lock();
        if (!w) return;
        auto cb_ptr = cb_;
        w->Post([cb_ptr, ec, resp = std::move(resp)]() mutable {
            if (!cb_ptr->valid()) return;
            if (ec)
                (*cb_ptr)(ec.message, sol::lua_nil);
            else
            {
                lua_State* L = cb_ptr->lua_state();
                (*cb_ptr)("", RedisValueToLua(L, resp));
            }
        });
    }

private:
    gb::WorkerWeakPtr                worker_;
    std::shared_ptr<sol::main_function>   cb_;
};

// ── 命令组注册入口（按命令类别分文件实现）──
void RegisterRedisConnection(sol::table& redis);  // 连接与连接池状态
void RegisterRedisKv(sol::table& redis);  // KV 异步
void RegisterRedisHash(sol::table& redis);  // Hash 异步
void RegisterRedisList(sol::table& redis);  // List 异步
void RegisterRedisZSet(sol::table& redis);  // Sorted Set 异步
void RegisterRedisKey(sol::table& redis);  // Key 管理异步
void RegisterRedisGeneric(sol::table& redis);  // 泛型异步命令
void RegisterRedisAwait(sol::table& redis);  // Lua 协程桥接
} // export
