module;
#include <cmath>
#include <source_location>
#include <map>
#include <mutex>
#include <thread>

#include <string>
#include <vector>
#include <memory>
#include <utility>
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
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
// ═════════════════════════════════════════════════════════════════════════════
// 全局状态
// ═════════════════════════════════════════════════════════════════════════════

namespace {

/// 全局 PG IO 上下文（供 Lua 全局连接使用）。
/// 服务器进程：复用 ServerApp 注册的共享 IO 池（ProcessIoContext），不建线程。
/// 非服务器进程（db_test 等）：回退到自建 io_context + 后台线程。
Asio::io_context g_pg_io_ctx;
/// work_guard 防止 io_context::run() 在无待处理事件时退出。
/// 若无此 guard，g_pg_io_thread 启动后立即退出 → AsyncConnect 等 post 的事件永不执行。
using WorkGuard = Asio::executor_work_guard<Asio::io_context::executor_type>;
std::unique_ptr<WorkGuard> g_pg_work_guard;
std::thread             g_pg_io_thread;
bool                    g_pg_thread_started = false;

/// 回退模式（非服务器进程）按需启动后台 IO 线程，避免注册阶段空转线程泄漏
void EnsurePgIoThread()
{
    if (g_pg_thread_started)
        return;
    g_pg_thread_started = true;
    g_pg_work_guard = std::make_unique<WorkGuard>(
        Asio::make_work_guard(g_pg_io_ctx));
    g_pg_io_thread = std::thread([]() { g_pg_io_ctx.run(); });
    g_pg_io_thread.detach();
}

/// 中间件使用的 io_context：轮询服务器共享池（每次取下一个 worker），回退到自有上下文。
Asio::io_context& GetPgIoContext()
{
    if (Asio::io_context* shared = gb::ProcessIoContext::TryGet())
        return *shared;
    EnsurePgIoThread();
    return g_pg_io_ctx;
}

/// 保护 g_pg_conns / g_default_db 的互斥锁。
std::mutex g_pg_mutex;

/// 命名 PG 连接（通过 AsyncConnect(db, cfg, cb) 设置）。
/// 与 db_server 的多 database 模型对齐：一个 PG 实例上可同时持有多个库的连接。
std::map<std::string, std::shared_ptr<gb::PgConnection>> g_pg_conns;
/// 默认连接名：旧式 AsyncConnect(cfg, cb) 落到这里，pg.Use(db) 可切换。
std::string g_default_db = "default";

/// 取当前默认连接（快照，保持 shared_ptr 使连接在使用期间不析构）。
std::shared_ptr<gb::PgConnection> ResolvePgConn()
{
    std::lock_guard<std::mutex> lock(g_pg_mutex);
    auto it = g_pg_conns.find(g_default_db);
    return it == g_pg_conns.end() ? nullptr : it->second;
}

} // namespace

/// 受控关闭：异步关闭全局 PG 连接（与 CloseRedisPool 对称，必须在共享 IO 池销毁前调用）。
void ClosePgConnection()
{
    {
        std::lock_guard<std::mutex> lock(g_pg_mutex);
        for (auto& [name, conn] : g_pg_conns)
        {
            if (conn) conn->AsyncClose([]() {});
        }
        g_pg_conns.clear();
    }
    if (g_pg_thread_started)
    {
        g_pg_work_guard.reset();
        g_pg_io_ctx.stop();
        g_pg_thread_started = false;
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// 辅助函数 — DbValue / DbResult ↔ Lua 类型转换
// ═════════════════════════════════════════════════════════════════════════════

/// 将 Lua 值转为 DbValue。
static gb::DbValue LuaValueToDbValue(sol::object obj)
{
    if (obj == sol::lua_nil)
        return gb::DbValue(nullptr);

    if (obj.is<bool>())
        return gb::DbValue(obj.as<bool>());

    if (obj.is<int64_t>())
        return gb::DbValue(obj.as<int64_t>());

    if (obj.is<double>())
        return gb::DbValue(obj.as<double>());

    if (obj.is<std::string>())
        return gb::DbValue(obj.as<std::string>());

    if (obj.is<const char*>())
        return gb::DbValue(obj.as<const char*>());

    // 回退：tostring
    return gb::DbValue(
        sol::state_view(obj.lua_state())["tostring"](obj).get<std::string>());
}

/// 将 DbValue 转为 sol::object（用于结果行）。
static sol::object DbValueToLua(lua_State* L, const gb::DbValue& val)
{
    if (val.is_null())
        return sol::lua_nil;

    switch (val.type())
    {
    case gb::DbFieldType::BOOL:
        return sol::make_object(L, val.as_bool());
    case gb::DbFieldType::INT8:
    case gb::DbFieldType::INT16:
    case gb::DbFieldType::INT32:
    case gb::DbFieldType::INT64:
        return sol::make_object(L, val.as_int64());
    case gb::DbFieldType::UINT64:
        return sol::make_object(L, static_cast<double>(val.as_uint64()));
    case gb::DbFieldType::FLOAT:
        return sol::make_object(L, val.as_float());
    case gb::DbFieldType::DOUBLE:
        return sol::make_object(L, val.as_double());
    // 类型名常量：NUMERIC/DATE/TIME/TIMESTAMP/UUID/JSON/INET/GEOMETRY/XML/ARRAY/BLOB…
    // 统一作为字符串返回
    default:
        return sol::make_object(L, std::string(val.as_string()));
    }
}

/// 将 DbResult（行结果集）转换为 Lua table array。
/// 每个元素是一个 field_name → value 的 table。
static sol::object DbResultToLua(lua_State* L, const gb::DbResult& result_ref)
{
    // 注意：next() 需要修改游标，因此需要一份可变拷贝。
    // 拷贝开销相对于 SQL 查询可忽略（仅复制 vector<DbRow>）。
    gb::DbResult r = result_ref;

    if (r.is_error())
    {
        gb::log::Error(std::source_location::current(), "[PostgreSQL] query error: {}", r.error().message);
        return sol::lua_nil;
    }

    if (r.rows_count() == 0)
    {
        // 空结果集：返回空 table
        return sol::make_object(L, sol::state_view(L).create_table());
    }

    sol::table result = sol::state_view(L).create_table();
    for (size_t i = 0; i < r.rows_count(); i++)
    {
        gb::DbRow db_row = r.next();   // 推进游标
        sol::table row   = sol::state_view(L).create_table();

        for (size_t j = 0; j < db_row.field_count(); j++)
        {
            const gb::DbField& field = db_row[j];
            row[field.name()] = DbValueToLua(L, field.value());
        }

        result[i + 1] = row;   // Lua 数组从 1 开始
    }
    return result;
}

// ═════════════════════════════════════════════════════════════════════════════
// 协程回调桥接 — 归一化到 Worker 主 Lua 状态
// ═════════════════════════════════════════════════════════════════════════════

/// 回调桥：把异步结果投回发起 Worker 线程。
/// main_function 保证回调归一化到 Worker 主线程的 lua_State（避免协程栈上的
/// resume 死锁；参考 Redis 的 LuaCbBridge::Create）。
/// PostAndInvoke 内部检查 protected_function_result：回调内 Lua 报错只记日志，
/// 不再把 sol::error 抛进 Worker 事件循环。
struct PgCallbackBridge
{
    std::weak_ptr<gb::Worker>           worker;
    std::shared_ptr<sol::main_function> cb;

    static std::shared_ptr<PgCallbackBridge> Create(gb::WorkerPtr w, sol::main_function fn)
    {
        auto b    = std::make_shared<PgCallbackBridge>();
        b->worker = std::move(w);
        b->cb     = std::make_shared<sol::main_function>(std::move(fn));
        return b;
    }

    /// fn 在发起 Worker 线程执行，参数为 main_function&，返回 protected_function_result。
    template <typename Fn>
    void PostAndInvoke(Fn&& fn) const
    {
        auto w = worker.lock();
        if (!w || !cb)
            return;
        auto cb_ptr = cb;
        w->Post([cb_ptr, fn = std::forward<Fn>(fn)]() mutable {
            if (!cb_ptr || !cb_ptr->valid())
                return;
            auto res = fn(*cb_ptr);
            if (!res.valid())
            {
                sol::error e = res;
                gb::log::Error(std::source_location::current(), "[PostgreSQL] lua callback error: {}", e.what());
            }
        });
    }
};

/// 回调错误（未连接 / 参数非法等），保证 Await 不会永久挂起。
template <typename T>
void ReplyError(const std::shared_ptr<PgCallbackBridge>& bridge, std::string err, T fallback)
{
    bridge->PostAndInvoke([err = std::move(err), fallback](sol::main_function& cb) {
        return cb(err, fallback);
    });
}

// ═════════════════════════════════════════════════════════════════════════════
// 注册函数
// ═════════════════════════════════════════════════════════════════════════════

void register_postgresql(std::shared_ptr<Script>& scriptPtr)
{
    // PG IO 上下文在真正使用时按需初始化（共享池优先，内部线程懒创建）
    auto pg = scriptPtr->create_table("pg");

    // ═══════════════════════════════════════════════════════════════════════
    // 异步 API — 所有操作不阻塞 Worker 线程
    //
    // 所有 async 方法使用 PgConnection 的内置异步回调 API，
    // 在 PG IO 线程上执行完毕后通过 w->Post() 将结果回调
    // 送回发起调用的 Worker 线程。
    //
    // 回调约定: callback(err, ...)
    //   err = "" 表示成功，非空为错误描述
    // ═══════════════════════════════════════════════════════════════════════

    // ── 异步连接 ──────────────────────────────────────────────────────────

    /// pg.AsyncConnect(config, callback(err, ok))
    /// pg.AsyncConnect(db_name, config, callback(err, ok))  -- 命名连接，多 database
    ///
    /// 异步连接 PostgreSQL。连接建立后保存为命名连接，供后续 Async* 调用使用。
    /// 旧式两参数签名落到默认连接（default），与既有脚本完全兼容。
    ///
    /// @usage
    ///   pg.AsyncConnect({host="127.0.0.1", port=5432, database="test",
    ///                    user="postgres", password=""}, function(err, ok)
    ///       if ok then log.Info("PG connected!") end
    ///   end)
    ///   pg.AsyncConnect("game", cfg, function(err, ok) ... end)
    pg["AsyncConnect"] = [](sol::variadic_args va) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        if (va.size() < 2)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncConnect 需要 (cfg, cb) 或 (db, cfg, cb)");
            return;
        }
        size_t idx = 0;
        std::string db_name;
        {
            std::lock_guard<std::mutex> lock(g_pg_mutex);
            db_name = g_default_db;
        }
        sol::object first = va[0];
        if (first.get_type() == sol::type::string)
        {
            db_name = first.as<std::string>();
            idx = 1;
        }
        if (va.size() < idx + 2 || db_name.empty())
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncConnect 参数不足或 db 名为空");
            return;
        }
        sol::object cb_obj = va[idx + 1];
        if (cb_obj.get_type() != sol::type::function)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncConnect callback 必须是函数");
            return;
        }
        auto bridge = PgCallbackBridge::Create(w, cb_obj.as<sol::main_function>());
        sol::object cfg_obj = va[idx];
        if (cfg_obj.get_type() != sol::type::table)
        {
            ReplyError(bridge, "config 必须是表", false);
            return;
        }
        sol::table cfg = cfg_obj.as<sol::table>();

        // 解析并校验 Lua 配置表 → DbConfig
        gb::DbConfig config;
        auto fail = [&](const std::string& msg) {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncConnect config invalid: {}", msg);
            ReplyError(bridge, msg, false);
        };

        auto read_str = [&](const char* key, std::string& val) -> bool {
            sol::object obj = cfg.get<sol::object>(key);
            if (obj == sol::lua_nil)
                return true;
            if (!obj.is<std::string>())
            {
                fail(std::string(key) + " 必须是字符串");
                return false;
            }
            val = obj.as<std::string>();
            return true;
        };
        auto read_int = [&](const char* key, int64_t& val, bool& has) -> bool {
            sol::object obj = cfg.get<sol::object>(key);
            if (obj == sol::lua_nil)
                return true;
            if (obj.is<int64_t>())
            {
                val = obj.as<int64_t>();
                has = true;
                return true;
            }
            if (obj.is<double>())
            {
                const double d = obj.as<double>();
                if (d == std::floor(d))
                {
                    val = static_cast<int64_t>(d);
                    has = true;
                    return true;
                }
            }
            fail(std::string(key) + " 必须是整数");
            return false;
        };

        int64_t port = 5432, timeout_sec = 5;
        bool    has_port = false, has_timeout = false;
        if (!read_str("host", config.host) || !read_str("user", config.user) ||
            !read_str("password", config.password) || !read_str("database", config.database) ||
            !read_str("schema", config.schema) ||
            !read_int("port", port, has_port) || !read_int("connect_timeout", timeout_sec, has_timeout))
            return;

        if (config.host.empty() || config.user.empty() || config.database.empty())
        {
            fail("host / user / database 均不能为空");
            return;
        }
        if (has_port && (port < 1 || port > 65535))
        {
            fail("port 超出范围 1..65535: " + std::to_string(port));
            return;
        }
        if (has_timeout && (timeout_sec < 1 || timeout_sec > 600))
        {
            fail("connect_timeout 超出范围 1..600 秒: " + std::to_string(timeout_sec));
            return;
        }
        config.port               = static_cast<uint16_t>(has_port ? port : 5432);
        config.connect_timeout_sec = static_cast<int>(has_timeout ? timeout_sec : 5);
        if (sol::object ssl_obj = cfg.get<sol::object>("use_ssl"); ssl_obj != sol::lua_nil)
        {
            if (!ssl_obj.is<bool>())
            {
                fail("use_ssl 必须是布尔值");
                return;
            }
            config.use_ssl = ssl_obj.as<bool>();
        }

        auto conn_ptr = std::make_shared<std::shared_ptr<gb::PgConnection>>(
            std::make_shared<gb::PgConnection>(GetPgIoContext()));
        // 连接级自动重连：断线后后台指数退避重试，恢复后 pg.IsConnected()/后续查询自动可用
        (*conn_ptr)->SetAutoReconnect(true);

        // 异步连接
        (*conn_ptr)->AsyncConnect(config, [bridge, conn_ptr, db_name](bool ok) {
            bridge->PostAndInvoke([conn_ptr, db_name, ok](sol::main_function& cb) {
                if (ok)
                {
                    // 登记到命名连接表（同名覆盖，自动重连的旧连接随之释放）
                    {
                        std::lock_guard<std::mutex> lock(g_pg_mutex);
                        g_pg_conns[db_name] = *conn_ptr;
                    }
                    return cb("", true);
                }
                gb::log::Error(std::source_location::current(), "[PostgreSQL] async connect failed");
                return cb("AsyncConnect failed", false);
            });
        });
    };

    // ── 异步关闭 ──────────────────────────────────────────────────────────

    /// pg.AsyncClose(callback(err))
    pg["AsyncClose"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto bridge = PgCallbackBridge::Create(w, std::move(cb));

        // 取出当前默认命名连接并从表中移除
        std::shared_ptr<gb::PgConnection> conn;
        {
            std::lock_guard<std::mutex> lock(g_pg_mutex);
            auto it = g_pg_conns.find(g_default_db);
            if (it != g_pg_conns.end())
            {
                conn = std::move(it->second);
                g_pg_conns.erase(it);
            }
        }

        if (!conn)
        {
            bridge->PostAndInvoke([](sol::main_function& cb) { return cb("not connected"); });
            return;
        }
        conn->AsyncClose([bridge]() {
            bridge->PostAndInvoke([](sol::main_function& cb) { return cb(""); });
        });
    };

    // ── 异步查询 ──────────────────────────────────────────────────────────

    /// pg.AsyncQuery(sql, ..., callback(err, rows))
    ///
    /// 异步查询。callback 在发起调用的 Worker 线程上执行。
    /// 最后一个参数是 callback function，之前的参数（若有）为 SQL 参数。
    ///
    /// @usage
    ///   pg.AsyncQuery("SELECT * FROM users", function(err, rows)
    ///       if err ~= "" then log.Error(err); return end
    ///       for _, row in ipairs(rows) do log.Info(row.name) end
    ///   end)
    ///   pg.AsyncQuery("SELECT * FROM users WHERE id = $1", 1, function(err, rows)
    ///       -- ...
    ///   end)
    pg["AsyncQuery"] = [](const std::string& sql, sol::variadic_args args) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        // 最后一个参数是 callback；缺失或类型不对时只能记日志（没有对象可回调）
        if (args.size() == 0)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncQuery 缺少 callback");
            return;
        }
        sol::object cb_obj = args[args.size() - 1];
        if (cb_obj.get_type() != sol::type::function)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncQuery 最后一个参数必须是 callback 函数");
            return;
        }
        sol::main_function cb = cb_obj.as<sol::main_function>();
        auto bridge = PgCallbackBridge::Create(w, std::move(cb));

        if (sql.empty())
        {
            ReplyError(bridge, "sql is empty", sol::lua_nil);
            return;
        }

        // 前面的参数是 SQL 参数
        bool has_params = (args.size() > 1);
        auto params = std::make_shared<std::vector<gb::DbValue>>();
        if (has_params)
        {
            params->reserve(args.size() - 1);
            for (size_t i = 0; i < args.size() - 1; i++)
                params->push_back(LuaValueToDbValue(args[i]));
        }

        // 获取全局连接（快照，保持 shared_ptr 使连接在使用期间不析构）
        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn)
        {
            ReplyError(bridge, "not connected", sol::lua_nil);
            return;
        }

        auto post_result = [bridge](gb::DbResult res) {
            bridge->PostAndInvoke([res = std::move(res)](sol::main_function& cb) {
                if (res.is_error())
                    return cb(res.error().message, sol::lua_nil);
                lua_State* L = cb.lua_state();
                return cb("", DbResultToLua(L, res));
            });
        };

        if (!has_params)
            conn->AsyncQuery(sql, std::move(post_result));
        else
            conn->AsyncQuery(sql, *params, std::move(post_result));
    };

    // ── 异步执行 ──────────────────────────────────────────────────────────

    /// pg.AsyncExecute(sql, ..., callback(err, n))
    ///
    /// 异步 DML。callback(n) 返回影响行数。
    ///
    /// @usage
    ///   pg.AsyncExecute("DELETE FROM users WHERE id = $1", 1, function(err, n)
    ///       if err ~= "" then log.Error(err); return end
    ///       log.Info("deleted " .. n .. " rows")
    ///   end)
    pg["AsyncExecute"] = [](const std::string& sql, sol::variadic_args args) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) {
            gb::log::Error(std::source_location::current(), "[AsyncExecute] no worker");
            return;
        }

        if (args.size() == 0)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncExecute 缺少 callback");
            return;
        }
        sol::object cb_obj = args[args.size() - 1];
        if (cb_obj.get_type() != sol::type::function)
        {
            gb::log::Error(std::source_location::current(), "[PostgreSQL] AsyncExecute 最后一个参数必须是 callback 函数");
            return;
        }
        sol::main_function cb = cb_obj.as<sol::main_function>();
        auto bridge = PgCallbackBridge::Create(w, std::move(cb));

        if (sql.empty())
        {
            ReplyError(bridge, "sql is empty", 0);
            return;
        }

        bool has_params = (args.size() > 1);
        auto params = std::make_shared<std::vector<gb::DbValue>>();
        if (has_params)
        {
            params->reserve(args.size() - 1);
            for (size_t i = 0; i < args.size() - 1; i++)
                params->push_back(LuaValueToDbValue(args[i]));
        }

        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn)
        {
            ReplyError(bridge, "not connected", 0);
            return;
        }

        // 统一走 AsyncQuery 拿完整 DbResult：PgConnection::AsyncExecute 的
        // 回调签名只有 uint64_t（丢弃错误信息），失败时会误报 err=""。
        auto post_result = [bridge](gb::DbResult res) {
            bridge->PostAndInvoke([res = std::move(res)](sol::main_function& cb) {
                if (res.is_error())
                    return cb(res.error().message, 0);
                return cb("", static_cast<uint64_t>(res.affected_rows()));
            });
        };

        if (!has_params)
            conn->AsyncQuery(sql, std::move(post_result));
        else
            conn->AsyncQuery(sql, *params, std::move(post_result));
    };

    // ── 异步事务 ──────────────────────────────────────────────────────────

    /// pg.AsyncBegin(callback(err, ok))
    pg["AsyncBegin"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        auto bridge = PgCallbackBridge::Create(w, std::move(cb));
        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn)
        {
            ReplyError(bridge, "not connected", false);
            return;
        }

        conn->AsyncBegin([bridge](bool ok) {
            bridge->PostAndInvoke([ok](sol::main_function& cb) {
                return cb(ok ? "" : "BEGIN failed", ok);
            });
        });
    };

    /// pg.AsyncCommit(callback(err, ok))
    pg["AsyncCommit"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        auto bridge = PgCallbackBridge::Create(w, std::move(cb));
        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn)
        {
            ReplyError(bridge, "not connected", false);
            return;
        }

        conn->AsyncCommit([bridge](bool ok) {
            bridge->PostAndInvoke([ok](sol::main_function& cb) {
                return cb(ok ? "" : "COMMIT failed", ok);
            });
        });
    };

    /// pg.AsyncRollback(callback(err, ok))
    pg["AsyncRollback"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        auto bridge = PgCallbackBridge::Create(w, std::move(cb));
        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn)
        {
            ReplyError(bridge, "not connected", false);
            return;
        }

        conn->AsyncRollback([bridge](bool ok) {
            bridge->PostAndInvoke([ok](sol::main_function& cb) {
                return cb(ok ? "" : "ROLLBACK failed", ok);
            });
        });
    };

    // ── 同步查询（仅连接状态） ────────────────────────────────────────────

    /// pg.IsConnected() → boolean（当前默认连接）
    pg["IsConnected"] = []() -> bool {
        auto conn = ResolvePgConn();
        return conn && conn->IsConnected();
    };

    /// pg.Use(db_name) → boolean：切换后续 Async* 走的命名连接。
    pg["Use"] = [](const std::string& db_name) -> bool {
        std::lock_guard<std::mutex> lock(g_pg_mutex);
        if (db_name.empty() || g_pg_conns.find(db_name) == g_pg_conns.end())
            return false;
        g_default_db = db_name;
        return true;
    };

    /// pg.Databases() → { db_name, ... }：已建立的命名连接列表。
    pg["Databases"] = [](sol::this_state ts) {
        lua_State* L = ts;
        sol::table  out = sol::state_view(L).create_table();
        std::lock_guard<std::mutex> lock(g_pg_mutex);
        int i = 1;
        for (const auto& [name, conn] : g_pg_conns)
            out[i++] = name;
        return out;
    };

    // ═══════════════════════════════════════════════════════════════════════
    // Lua 协程桥接 — pg.Await(method, ...)
    //
    // 允许在 Lua 协程中以同步风格写异步代码：
    //
    //   local co = coroutine.create(function()
    //       local err, rows = pg.Await("Query", "SELECT * FROM users")
    //       for _, row in ipairs(rows) do log.Info(row.name) end
    //   end)
    //   coroutine.resume(co)
    //
    // 原理：Await 调用对应的 AsyncXxx 方法，传入一个回调；
    // 回调保存结果并 coroutine.resume 恢复协程；
    // Await 调用 coroutine.yield 挂起等待。
    // ═══════════════════════════════════════════════════════════════════════

    lua_State* L = pg.lua_state();
    if (luaL_dostring(L, R"(
        if not pg.Await then
            function pg.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("pg.Await() must be called from a coroutine")
                end

                local args = table.pack(...)
                local results = nil
                local yielded = false

                local function cb(...)
                    results = table.pack(...)
                    if yielded then
                        local ok, err = coroutine.resume(co)
                        if not ok then
                            error("[pg.Await] resume failed: " .. tostring(err))
                        end
                    end
                end

                args[args.n + 1] = cb
                local async_fn = pg["Async" .. method]
                if not async_fn then
                    error("Unknown async method: pg.Async" .. method)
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

        -- 语法糖：为每个已有 Async<Name> 生成 pg.Sync<Name>(...)
        -- 等价于 pg.Await("<Name>", ...)，必须在协程内调用。
        if not pg.SyncQuery then
            local suffixes = {}
            for name, fn in pairs(pg) do
                if type(name) == "string" and type(fn) == "function"
                   and name:sub(1, 5) == "Async" then
                    suffixes[#suffixes + 1] = name:sub(6)
                end
            end
            for _, suffix in ipairs(suffixes) do
                local method = suffix
                local key = "Sync" .. suffix
                if pg[key] == nil then
                    pg[key] = function(...)
                        return pg.Await(method, ...)
                    end
                end
            end
        end
    )") != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        gb::log::Error(std::source_location::current(), "[PostgreSQL] failed to register pg.Await: {}", msg ? msg : "unknown");
        lua_pop(L, 1);
    }

    gb::log::Info(std::source_location::current(), "PostgreSQL Lua API registered (async + await)");
}
