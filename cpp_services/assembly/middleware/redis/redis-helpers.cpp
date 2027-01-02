module;

#include <cmath>
#include <source_location>
#include <string>
#include <thread>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <asio/error.hpp>
#include <optional>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.base;
import gb.net.io;
import gb.runtime.redis;
import gb.runtime.worker;
import gb.script.core;
// 注册辅助：全局 IO 上下文、连接池、配置解析与 Lua 值转换。

// ═════════════════════════════════════════════════════════════════════════════
// 全局 Redis IO 上下文（供 Lua 全局连接池使用）。
//
// 服务器进程：复用 ServerApp 注册的共享 IO 池（ProcessIoContext），不建线程。
// 非服务器进程（db_test 等）：回退到自建 io_context + 后台线程。
// RedisConnection 只持有其引用，不创建线程。
// ═════════════════════════════════════════════════════════════════════════════

namespace {

Asio::io_context            g_redis_io_ctx;
using WorkGuard = Asio::executor_work_guard<Asio::io_context::executor_type>;
std::unique_ptr<WorkGuard>         g_redis_work_guard;
std::thread                        g_redis_io_thread;
bool                               g_redis_thread_started = false;

/// 中间件使用的 io_context：轮询服务器共享池（每次取下一个 worker），回退到自有上下文。
Asio::io_context& GetRedisIoContext()
{
    if (Asio::io_context* shared = gb::ProcessIoContext::TryGet())
        return *shared;
    return g_redis_io_ctx;
}

} // namespace

// ═════════════════════════════════════════════════════════════════════════════
// 全局 Redis 连接池（所有 Worker 共享）
//
// ⚠️ 堆分配 + 永不销毁 — 避免静态析构顺序问题。
// 程序退出时由 OS 回收，连接在受控关闭阶段通过 CloseRedisPool() 提前关闭。
// ═════════════════════════════════════════════════════════════════════════════

static RedisConnectionPool* g_redis_pool_ptr = nullptr;

RedisConnectionPool& GetRedisPool()
{
    if (!g_redis_pool_ptr)
        g_redis_pool_ptr = new RedisConnectionPool(GetRedisIoContext());
    return *g_redis_pool_ptr;
}

void CloseRedisPool()
{
    if (g_redis_pool_ptr)
        // 只静默不销毁连接：池对象本身按设计永不析构（避免静态析构顺序问题），
        // 保留连接对象可避免节点关闭期间仍持有原始 RedisConnection* 的 Lua 异步任务悬垂。
        g_redis_pool_ptr->Quiesce();
    // 回退模式（非服务器进程）自建的 IO 线程：停止事件循环并允许后续重建
    if (g_redis_thread_started)
    {
        g_redis_work_guard.reset();
        g_redis_io_ctx.stop();
        g_redis_thread_started = false;
    }
}

/// 确保 Redis IO 上下文在运行。服务器进程共享池已由 ServerApp 启动，无需自建线程。
void EnsureRedisIoThread()
{
    if (gb::ProcessIoContext::HasPool())
        return;
    if (!g_redis_thread_started)
    {
        g_redis_thread_started = true;
        g_redis_work_guard = std::make_unique<WorkGuard>(
            Asio::make_work_guard(g_redis_io_ctx));
        g_redis_io_thread = std::thread([]() { g_redis_io_ctx.run(); });
        g_redis_io_thread.detach();
    }
}

// ════════════════════════════════════════════════════════════════════════
// 泛型命令辅助函数 — RedisValue → Lua 类型转换
// ════════════════════════════════════════════════════════════════════════

/// 将 RedisValue 递归转换为 sol::object。
auto RedisValueToLua(lua_State* L, const RedisValue& v) -> sol::object
{
    if (v.is_nil())
        return sol::lua_nil;
    if (v.is_error())
    {
        gb::log::Error(std::source_location::current(), "Redis error: {}", v.error_msg);
        return sol::lua_nil;
    }
    if (v.is_bool())
        return sol::make_object(L, v.bool_val);
    if (v.is_int())
        return sol::make_object(L, v.int_val);
    if (v.is_double())
        return sol::make_object(L, v.dbl_val);
    if (v.is_str())
        return sol::make_object(L, v.str_val);
    if (v.is_array())
    {
        // 统一按数组返回，避免把任意偶数长度字符串数组（如 LRANGE 结果）
        // 误判为 ZRANGE WITHSCORES 的 {member, score} 结构；
        // 需要 pair 结构的接口（AsyncZRangeWithScores 等）走专用转换路径。
        sol::table t = sol::state_view(L).create_table();
        for (size_t i = 0; i < v.array_val->size(); ++i)
            t[i + 1] = RedisValueToLua(L, (*v.array_val)[i]);
        return t;
    }
    if (v.is_map())
    {
        sol::table t = sol::state_view(L).create_table();
        for (const auto& kv : *v.map_val)
            t[kv.first] = RedisValueToLua(L, kv.second);
        return t;
    }
    return sol::lua_nil;
}


std::once_flag& GetRedisInitFlag()
{
    static std::once_flag flag;
    return flag;
}

/// 从 Lua config table 解析并校验 RedisConfig。
/// 校验项：host 非空、port 1..65535、db 0..15、pool_size 1..64、timeout 100..600000ms。
bool ParseConfig(const sol::table& cfg, RedisConfig& config, std::string& err)
{
    config = RedisConfig{};

    auto read_str = [&](const char* key, std::string& val) -> bool {
        sol::object obj = cfg.get<sol::object>(key);
        if (obj == sol::lua_nil)
            return true;
        if (!obj.is<std::string>())
        {
            err = std::string(key) + " 必须是字符串";
            return false;
        }
        val = obj.as<std::string>();
        return true;
    };

    auto read_int = [&](const char* key, int64_t& val) -> bool {
        sol::object obj = cfg.get<sol::object>(key);
        if (obj == sol::lua_nil)
            return true;
        if (obj.is<int64_t>())
        {
            val = obj.as<int64_t>();
            return true;
        }
        if (obj.is<double>())
        {
            const double d = obj.as<double>();
            if (d == std::floor(d))
            {
                val = static_cast<int64_t>(d);
                return true;
            }
        }
        err = std::string(key) + " 必须是整数";
        return false;
    };

    std::string host;
    std::string password;
    int64_t     port      = 6379;
    int64_t     db        = 0;
    int64_t     pool_size = 4;
    int64_t     timeout   = 5000;

    if (!read_str("host", host) || !read_str("password", password) ||
        !read_int("port", port) || !read_int("db", db) ||
        !read_int("pool_size", pool_size) || !read_int("timeout", timeout))
        return false;

    if (host.empty())
    {
        err = "host 不能为空";
        return false;
    }
    if (port < 1 || port > 65535)
    {
        err = "port 超出范围 1..65535: " + std::to_string(port);
        return false;
    }
    if (db < 0 || db > 15)
    {
        err = "db 超出范围 0..15: " + std::to_string(db);
        return false;
    }
    if (pool_size < 1 || pool_size > 64)
    {
        err = "pool_size 超出范围 1..64: " + std::to_string(pool_size);
        return false;
    }
    if (timeout < 100 || timeout > 600000)
    {
        err = "timeout 超出范围 100..600000(ms): " + std::to_string(timeout);
        return false;
    }

    config.host       = host;
    config.port       = static_cast<uint16_t>(port);
    config.password   = password;
    config.db_index   = static_cast<int>(db);
    config.pool_size  = static_cast<int>(pool_size);
    config.timeout_ms = static_cast<int>(timeout);
    return true;
}

/// 从 Lua 获取连接（内部辅助）。
RedisConnection* GetConn()
{
    // 服务器进程：优先复用进程级 RedisRuntime（由 assembly 按 config.yml 初始化，C++/Lua 共用）；
    // 单测/无 ServerApp 的脚本仍走下方 Lua 独立连接池（redis.Connect 初始化）。
    if (gb::RedisRuntime::Instance().IsInitialized())
        return gb::RedisRuntime::Instance().GetConnection();
    EnsureRedisIoThread();
    std::call_once(GetRedisInitFlag(), []() {
        RedisConfig default_cfg;
        gb::log::Warn(std::source_location::current(), "redis.Connect() not called, using default config {}:{}",
                 default_cfg.host, default_cfg.port);
        GetRedisPool().Init(default_cfg);
    });
    return GetRedisPool().GetConnection();
}
