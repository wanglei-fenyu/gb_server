#include "register_postgresql.h"
#include "define/define.h"
#include "pg_connection.h"          // PgConnection（异步回调 API）
#include "db_config.h"              // DbConfig
#include "misc/process_io_context.h"
#include "worker/worker_manager.h"
#include "script/script.h"          // Script（用于 lua_xmove 迁移到主状态）
#include "log/log.h"
#include <map>
#include <mutex>
#include <thread>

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
        LOG_ERROR("[PostgreSQL] query error: {}", r.error().message);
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

/// 将回调归一化到 Worker 主线程的 lua_State。
///
/// ⚠️ 关键：sol::function 在协程上下文创建时会引用协程的 lua_State，
/// 导致后续 (*cb_ptr)(args) 在协程栈上执行（而非主线程），
/// 从而与 coroutine.yield/resume 产生冲突（尝试 resume 一个 running 的协程）。
/// 统一使用 sol::main_function —— 构造时把 lua_State 归一化到主线程
/// （registry 引用全局有效），回调始终在主 Lua 状态上安全执行。
///
/// 参考 Redis 的 LuaCbBridge::Create（register_redis.cpp）。
static auto BridgeCallback(gb::WorkerPtr w, sol::main_function cb)
    -> std::shared_ptr<sol::main_function>
{
    return std::make_shared<sol::main_function>(std::move(cb));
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
            LOG_ERROR("[PostgreSQL] AsyncConnect 需要 (cfg, cb) 或 (db, cfg, cb)");
            return;
        }
        size_t idx = 0;
        std::string db_name;
        {
            std::lock_guard<std::mutex> lock(g_pg_mutex);
            db_name = g_default_db;
        }
        sol::object first = va[0];
        if (first.is<std::string>())
        {
            db_name = first.as<std::string>();
            idx = 1;
        }
        if (va.size() < idx + 2 || db_name.empty())
        {
            LOG_ERROR("[PostgreSQL] AsyncConnect 参数不足或 db 名为空");
            return;
        }
        sol::table         cfg = va[idx].as<sol::table>();
        sol::main_function cb  = va[idx + 1].as<sol::main_function>();

        auto cb_ptr = BridgeCallback(w, std::move(cb));

        // 解析并校验 Lua 配置表 → DbConfig
        gb::DbConfig config;
        auto fail = [&](const std::string& msg) {
            LOG_ERROR("[PostgreSQL] AsyncConnect config invalid: {}", msg);
            try {
                (*cb_ptr)(msg, false);
            } catch (const sol::error& e) {
                LOG_ERROR("[PostgreSQL] error callback sol::error: {}", e.what());
            } catch (const std::exception& e) {
                LOG_ERROR("[PostgreSQL] error callback std::exception: {}", e.what());
            } catch (...) {
                LOG_ERROR("[PostgreSQL] error callback unknown exception");
            }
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

        auto weak_w   = std::weak_ptr<gb::Worker>(w);
        auto conn_ptr = std::make_shared<std::shared_ptr<gb::PgConnection>>(
            std::make_shared<gb::PgConnection>(GetPgIoContext()));
        // 连接级自动重连：断线后后台指数退避重试，恢复后 pg.IsConnected()/后续查询自动可用
        (*conn_ptr)->SetAutoReconnect(true);

        // 异步连接
        (*conn_ptr)->AsyncConnect(config, [cb_ptr, weak_w, conn_ptr, db_name](bool ok) {
            auto w = weak_w.lock();
            if (!w || !cb_ptr->valid()) return;

            w->Post([cb_ptr, ok, conn_ptr, db_name]() {
                if (!cb_ptr->valid()) {
                    LOG_ERROR("[PostgreSQL] cb_ptr invalid before call");
                    return;
                }
                if (ok)
                {
                    // 登记到命名连接表（同名覆盖，自动重连的旧连接随之释放）
                    {
                        std::lock_guard<std::mutex> lock(g_pg_mutex);
                        g_pg_conns[db_name] = *conn_ptr;
                    }
                    try {
                        (*cb_ptr)("", true);
                    } catch (const sol::error& e) {
                        LOG_ERROR("[PostgreSQL] callback sol::error: {}", e.what());
                    } catch (const std::exception& e) {
                        LOG_ERROR("[PostgreSQL] callback std::exception: {}", e.what());
                    } catch (...) {
                        LOG_ERROR("[PostgreSQL] callback unknown exception");
                    }
                }
                else
                {
                    LOG_ERROR("[PostgreSQL] async connect failed");
                    try {
                        (*cb_ptr)("AsyncConnect failed", false);
                    } catch (const sol::error& e) {
                        LOG_ERROR("[PostgreSQL] error callback sol::error: {}", e.what());
                    } catch (const std::exception& e) {
                        LOG_ERROR("[PostgreSQL] error callback std::exception: {}", e.what());
                    } catch (...) {
                        LOG_ERROR("[PostgreSQL] error callback unknown exception");
                    }
                }
            });
        });
    };

    // ── 异步关闭 ──────────────────────────────────────────────────────────

    /// pg.AsyncClose(callback(err))
    pg["AsyncClose"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;
        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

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

        if (conn)
        {
            conn->AsyncClose([cb_ptr, weak_w]() {
                auto w = weak_w.lock();
                if (!w || !cb_ptr->valid()) return;
                w->Post([cb_ptr]() {
                    if (cb_ptr->valid())
                        (*cb_ptr)("");
                });
            });
        }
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

        // 最后一个参数是 callback
        if (args.size() == 0) return;
        sol::main_function cb = args[args.size() - 1].as<sol::main_function>();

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
        if (!conn) return;

        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

        if (!has_params)
        {
            conn->AsyncQuery(sql,
                [cb_ptr, weak_w](gb::DbResult res) {
                    auto w = weak_w.lock();
                    if (!w || !cb_ptr->valid()) return;
                    w->Post([cb_ptr, res = std::move(res)]() {
                        if (!cb_ptr->valid()) return;
                        lua_State* L = cb_ptr->lua_state();
                        if (res.is_error())
                            (*cb_ptr)(res.error().message, sol::lua_nil);
                        else
                            (*cb_ptr)("", DbResultToLua(L, res));
                    });
                });
        }
        else
        {
            conn->AsyncQuery(sql, *params,
                [cb_ptr, weak_w](gb::DbResult res) {
                    auto w = weak_w.lock();
                    if (!w || !cb_ptr->valid()) return;
                    w->Post([cb_ptr, res = std::move(res)]() {
                        if (!cb_ptr->valid()) return;
                        lua_State* L = cb_ptr->lua_state();
                        if (res.is_error())
                            (*cb_ptr)(res.error().message, sol::lua_nil);
                        else
                            (*cb_ptr)("", DbResultToLua(L, res));
                    });
                });
        }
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
            LOG_ERROR("[AsyncExecute] no worker");
            return;
        }

        if (args.size() == 0) {
            LOG_ERROR("[AsyncExecute] no callback arg");
            return;
        }
        sol::main_function cb = args[args.size() - 1].as<sol::main_function>();

        bool has_params = (args.size() > 1);
        auto params = std::make_shared<std::vector<gb::DbValue>>();
        if (has_params)
        {
            params->reserve(args.size() - 1);
            for (size_t i = 0; i < args.size() - 1; i++)
                params->push_back(LuaValueToDbValue(args[i]));
        }

        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn) {
            LOG_ERROR("[AsyncExecute] no connection");
            return;
        }

        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

        // 统一走 AsyncQuery 拿完整 DbResult：PgConnection::AsyncExecute 的
        // 回调签名只有 uint64_t（丢弃错误信息），失败时会误报 err=""。
        auto post_result = [cb_ptr, weak_w](gb::DbResult res) {
            auto w = weak_w.lock();
            if (!w || !cb_ptr->valid()) return;
            w->Post([cb_ptr, res = std::move(res)]() {
                if (!cb_ptr->valid()) return;
                if (res.is_error())
                    (*cb_ptr)(res.error().message, 0);
                else
                    (*cb_ptr)("", static_cast<uint64_t>(res.affected_rows()));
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

        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn) return;

        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

        conn->AsyncBegin([cb_ptr, weak_w](bool ok) {
            auto w = weak_w.lock();
            if (!w || !cb_ptr->valid()) return;
            w->Post([cb_ptr, ok]() {
                if (cb_ptr->valid())
                    (*cb_ptr)(ok ? "" : "BEGIN failed", ok);
            });
        });
    };

    /// pg.AsyncCommit(callback(err, ok))
    pg["AsyncCommit"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn) return;

        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

        conn->AsyncCommit([cb_ptr, weak_w](bool ok) {
            auto w = weak_w.lock();
            if (!w || !cb_ptr->valid()) return;
            w->Post([cb_ptr, ok]() {
                if (cb_ptr->valid())
                    (*cb_ptr)(ok ? "" : "COMMIT failed", ok);
            });
        });
    };

    /// pg.AsyncRollback(callback(err, ok))
    pg["AsyncRollback"] = [](sol::main_function cb) {
        auto w = gb::WorkerManager::Instance()->GetCurWorker();
        if (!w) return;

        std::shared_ptr<gb::PgConnection> conn = ResolvePgConn();
        if (!conn) return;

        auto cb_ptr = BridgeCallback(w, std::move(cb));
        auto weak_w = std::weak_ptr<gb::Worker>(w);

        conn->AsyncRollback([cb_ptr, weak_w](bool ok) {
            auto w = weak_w.lock();
            if (!w || !cb_ptr->valid()) return;
            w->Post([cb_ptr, ok]() {
                if (cb_ptr->valid())
                    (*cb_ptr)(ok ? "" : "ROLLBACK failed", ok);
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
    luaL_dostring(L, R"(
        if not pg.Await then
            function pg.Await(method, ...)
                local co, ismain = coroutine.running()
                if not co or ismain then
                    error("pg.Await() must be called from a coroutine")
                end

                local args = { ... }
                local results = nil
                local yielded = false

                local function cb(...)
                    results = { ... }
                    if yielded then
                        coroutine.resume(co)
                    end
                end

                args[#args + 1] = cb
                local async_fn = pg["Async" .. method]
                if not async_fn then
                    error("Unknown async method: pg.Async" .. method)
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

    LOG_INFO("PostgreSQL Lua API registered (async + await)");
}
