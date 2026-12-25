#include "redis_connection.h"
#include "define/define.h"
#include "register_redis.h"
#include "redis_pool.h"
#include "misc/process_io_context.h"
#include "worker/worker_manager.h"
#include "log/log.h"
#include <mutex>
#include <thread>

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

static RedisConnectionPool& GetRedisPool()
{
    if (!g_redis_pool_ptr)
        g_redis_pool_ptr = new RedisConnectionPool(GetRedisIoContext());
    return *g_redis_pool_ptr;
}

void CloseRedisPool()
{
    if (g_redis_pool_ptr)
        g_redis_pool_ptr->CloseAll();
    // 回退模式（非服务器进程）自建的 IO 线程：停止事件循环并允许后续重建
    if (g_redis_thread_started)
    {
        g_redis_work_guard.reset();
        g_redis_io_ctx.stop();
        g_redis_thread_started = false;
    }
}

/// 确保 Redis IO 上下文在运行。服务器进程共享池已由 ServerApp 启动，无需自建线程。
static void EnsureRedisIoThread()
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
static auto RedisValueToLua(lua_State* L, const RedisValue& v) -> sol::object
{
    if (v.is_nil())
        return sol::lua_nil;
    if (v.is_error())
    {
        LOG_ERROR("Redis error: {}", v.error_msg);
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


static std::once_flag& GetRedisInitFlag()
{
    static std::once_flag flag;
    return flag;
}

/// 从 Lua config table 解析并校验 RedisConfig。
/// 校验项：host 非空、port 1..65535、db 0..15、pool_size 1..64、timeout 100..600000ms。
static bool ParseConfig(const sol::table& cfg, RedisConfig& config, std::string& err)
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
static RedisConnection* GetConn()
{
    EnsureRedisIoThread();
    std::call_once(GetRedisInitFlag(), []() {
        RedisConfig default_cfg;
        LOG_WARN("redis.Connect() not called, using default config {}:{}",
                 default_cfg.host, default_cfg.port);
        GetRedisPool().Init(default_cfg);
    });
    return GetRedisPool().GetConnection();
}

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
        if (!w) { LOG_WARN("[PostCbBool] worker expired"); return; }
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
                    LOG_ERROR("[PostCbBool] callback LUA ERROR: {}", err.what());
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

// ═════════════════════════════════════════════════════════════════════════════
// 注册函数
// ═════════════════════════════════════════════════════════════════════════════

void register_redis(std::shared_ptr<Script>& scriptPtr)
{
    auto redis = scriptPtr->create_table("redis");

    // ── 连接 ──────────────────────────────────────────────────────────────

    /// redis.Connect({host="...", port=6379, password="", db=0,
    ///                 pool_size=4, timeout=5000})
    /// @return boolean 是否连接成功（第一次调用后忽略后续参数）
    redis["Connect"] = [](sol::table cfg) -> bool {
        RedisConfig config;
        std::string err;
        if (!ParseConfig(cfg, config, err))
        {
            LOG_ERROR("redis.Connect config invalid: {}", err);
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
        return GetRedisPool().IsHealthy();
    };

    // ═══════════════════════════════════════════════════════════════════════
    // 异步回调接口
    //
    // 所有回调签名: callback(err, [val...])
    //   err = "" 表示成功，非空为错误描述
    //   回调在发起调用的 Worker 线程上执行
    // ═══════════════════════════════════════════════════════════════════════

    // ── KV 异步 ──

    /// redis.AsyncSet(key, value, callback(err))
    redis["AsyncSet"] = [](const std::string& key, const std::string& value,
                           sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncSet(key, value, [bridge](RedisError ec) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncSetEx(key, value, ttl, callback(err))
    redis["AsyncSetEx"] = [](const std::string& key, const std::string& value,
                             int64_t ttl, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncSetEx(key, value, ttl, [bridge](RedisError ec) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncGet(key, callback(err, val))
    redis["AsyncGet"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncGet(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncDel(key, callback(err, n))
    redis["AsyncDel"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncDel(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncExists(key, callback(err, exists))
    redis["AsyncExists"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncExists(key, [bridge](RedisError ec, bool exists) {
            bridge->PostCbBool(std::move(ec), exists);
        });
    };

    /// redis.AsyncIncr(key, callback(err, new_val))
    redis["AsyncIncr"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncIncr(key, [bridge](RedisError ec, int64_t val) {
            bridge->PostCb(std::move(ec), val);
        });
    };

    /// redis.AsyncIncrBy(key, delta, callback(err, new_val))
    redis["AsyncIncrBy"] = [](const std::string& key, int64_t delta, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncIncrBy(key, delta, [bridge](RedisError ec, int64_t val) {
            bridge->PostCb(std::move(ec), val);
        });
    };

    // ── Hash 异步 ──

    /// redis.AsyncHSet(key, field, value, callback(err, n))
    redis["AsyncHSet"] = [](const std::string& key, const std::string& field,
                            const std::string& value, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHSet(key, field, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncHGet(key, field, callback(err, val))
    redis["AsyncHGet"] = [](const std::string& key, const std::string& field,
                            sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHGet(key, field, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHDel(key, field, callback(err, n))
    redis["AsyncHDel"] = [](const std::string& key, const std::string& field,
                            sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHDel(key, field, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncHKeys(key, callback(err, {key, ...}))
    redis["AsyncHKeys"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHKeys(key, [bridge](RedisError ec, std::vector<std::string> val) {
            bridge->PostCbStrVec(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHVals(key, callback(err, {val, ...}))
    redis["AsyncHVals"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHVals(key, [bridge](RedisError ec, std::vector<std::string> val) {
            bridge->PostCbStrVec(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncHLen(key, callback(err, n))
    redis["AsyncHLen"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncHLen(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    // ── List 异步 ──

    /// redis.AsyncLPush(key, value, callback(err, len))
    redis["AsyncLPush"] = [](const std::string& key, const std::string& value,
                             sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncLPush(key, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncRPush(key, value, callback(err, len))
    redis["AsyncRPush"] = [](const std::string& key, const std::string& value,
                             sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncRPush(key, value, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncLPop(key, callback(err, val))
    redis["AsyncLPop"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncLPop(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncRPop(key, callback(err, val))
    redis["AsyncRPop"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncRPop(key, [bridge](RedisError ec, std::string val) {
            bridge->PostCbStr(std::move(ec), std::move(val));
        });
    };

    /// redis.AsyncLLen(key, callback(err, len))
    redis["AsyncLLen"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncLLen(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    // ── Sorted Set 异步 ──

    /// redis.AsyncZAdd(key, score, member, callback(err, n))
    redis["AsyncZAdd"] = [](const std::string& key, double score,
                            const std::string& member, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZAdd(key, score, member, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRange(key, start, stop, with_scores, callback(err, {val, ...}))
    redis["AsyncZRange"] = [](const std::string& key, int64_t start, int64_t stop,
                              bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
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
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRevRange(key, start, stop, with_scores,
                          [bridge](RedisError ec, std::vector<std::string> val) {
                              bridge->PostCbStrVec(std::move(ec), std::move(val));
                          });
    };

    /// redis.AsyncZCard(key, callback(err, count))
    redis["AsyncZCard"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZCard(key, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRem(key, member, callback(err, n))
    redis["AsyncZRem"] = [](const std::string& key, const std::string& member,
                            sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRem(key, member, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZScore(key, member, callback(err, score))
    redis["AsyncZScore"] = [](const std::string& key, const std::string& member,
                              sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZScore(key, member, [bridge](RedisError ec, double score) {
            bridge->PostCbDouble(std::move(ec), score);
        });
    };

    /// redis.AsyncZRank(key, member, callback(err, rank))
    redis["AsyncZRank"] = [](const std::string& key, const std::string& member,
                             sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRank(key, member, [bridge](RedisError ec, int64_t rank) {
            bridge->PostCb(std::move(ec), rank);
        });
    };

    /// redis.AsyncZRevRank(key, member, callback(err, rank))
    redis["AsyncZRevRank"] = [](const std::string& key, const std::string& member,
                                sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRevRank(key, member, [bridge](RedisError ec, int64_t rank) {
            bridge->PostCb(std::move(ec), rank);
        });
    };

    /// redis.AsyncZCount(key, min, max, callback(err, count))
    redis["AsyncZCount"] = [](const std::string& key, double min, double max,
                              sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZCount(key, min, max, [bridge](RedisError ec, int64_t count) {
            bridge->PostCb(std::move(ec), count);
        });
    };

    /// redis.AsyncZIncrBy(key, member, delta, callback(err, new_score))
    redis["AsyncZIncrBy"] = [](const std::string& key, const std::string& member,
                               double delta, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZIncrBy(key, member, delta, [bridge](RedisError ec, double score) {
            bridge->PostCbDouble(std::move(ec), score);
        });
    };

    /// redis.AsyncZRangeByScore(key, min, max, with_scores, callback(err, {val, ...}))
    redis["AsyncZRangeByScore"] = [](const std::string& key, double min, double max,
                                     bool with_scores, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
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
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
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
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRemRangeByRank(key, start, stop, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRemRangeByScore(key, min, max, callback(err, n))
    redis["AsyncZRemRangeByScore"] = [](const std::string& key, double min, double max,
                                        sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRemRangeByScore(key, min, max, [bridge](RedisError ec, int64_t n) {
            bridge->PostCb(std::move(ec), n);
        });
    };

    /// redis.AsyncZRangeWithScores(key, start, stop, callback(err, {{member, score}, ...}))
    redis["AsyncZRangeWithScores"] = [](const std::string& key, int64_t start, int64_t stop,
                                        sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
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
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncZRevRangeWithScores(key, start, stop,
                                    [bridge](RedisError ec,
                                             std::vector<std::pair<std::string, double>> pairs) {
                                        bridge->PostCbPairs(std::move(ec), std::move(pairs));
                                    });
    };

    // ── Key 管理异步 ──

    /// redis.AsyncExpire(key, seconds, callback(err))
    redis["AsyncExpire"] = [](const std::string& key, int64_t seconds, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncExpire(key, seconds, [bridge](RedisError ec, bool) {
            bridge->PostCb(std::move(ec));
        });
    };

    /// redis.AsyncTTL(key, callback(err, ttl))
    redis["AsyncTTL"] = [](const std::string& key, sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncTTL(key, [bridge](RedisError ec, int64_t ttl) {
            bridge->PostCb(std::move(ec), ttl);
        });
    };

    /// redis.AsyncPing(callback(err, ok))
    redis["AsyncPing"] = [](sol::main_function cb) {
        auto* c = GetConn();
        auto   w = gb::WorkerManager::Instance()->GetCurWorker();
        LOG_INFO("[AsyncPing] entered: c={} w={}", static_cast<void*>(c), static_cast<void*>(w.get()));
        if (!c || !w) return;
        auto bridge = LuaCbBridge::Create(w, std::move(cb));
        c->AsyncPing([bridge](RedisError ec, bool ok) {
            LOG_INFO("[AsyncPing] callback fired, ec={} ok={}", ec ? ec.message : "none", ok);
            bridge->PostCbBool(std::move(ec), ok);
        });
    };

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

    LOG_INFO("Redis Lua API registered (async + await)");
}
