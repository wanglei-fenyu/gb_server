#include "gb_base_prelude.h"
import gb.base.log;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.net.io;
import gb.script.core;

#include "lua/lua_runner.h"

#include "app/server_assembly.h"
#include "middleware/postgres/register_postgresql.h"
#include "middleware/redis/register_redis.h"
#include "network/http/register_http.h"
#include "worker/worker.h"
#include "worker/worker_manager.h"

#include <sol/sol.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>

namespace luatest
{

namespace
{

namespace fs = std::filesystem;

using Clock = std::chrono::steady_clock;

bool TraceEnabled()
{
    static const bool enabled = (std::getenv("GB_LUA_TRACE") != nullptr);
    return enabled;
}

#define LUA_TRACE(fmt, ...)                                                        \
    do                                                                             \
    {                                                                              \
        if (TraceEnabled())                                                        \
        {                                                                          \
            std::fprintf(stderr, "[lua-trace] " fmt "\n", ##__VA_ARGS__);          \
        }                                                                          \
    } while (0)

gb::WorkerPtr           g_worker;
std::shared_ptr<Script> g_script;
bool                    g_env_initialized = false;
bool                    g_init_attempted  = false;
std::string             g_init_error;
Clock::time_point       g_clock_base = Clock::now();

fs::path LuaRootDir()
{
    std::error_code ec;
    fs::path        p(__FILE__);
    if (p.is_relative())
    {
        fs::path abs = fs::absolute(p, ec);
        if (!ec)
            p = abs;
    }
    return p.parent_path();
}

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_clock_base).count();
}

/// 加载并执行一个 Lua 文件（不抛异常），失败时把错误信息写入 err。
bool LoadLuaFile(lua_State* L, const fs::path& file, std::string& err)
{
    std::string path_str = file.string();
    int         rc       = luaL_loadfile(L, path_str.c_str());
    if (rc != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        err             = msg ? msg : "luaL_loadfile failed";
        lua_pop(L, 1);
        return false;
    }
    rc = lua_pcall(L, 0, 0, 0);
    if (rc != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        err             = msg ? msg : "lua_pcall failed";
        lua_pop(L, 1);
        return false;
    }
    return true;
}

/// 读取 luatest._last_error() 的错误文本。
std::string LastLuaError(sol::protected_function& last_err_fn)
{
    if (!last_err_fn.valid())
        return {};
    auto r = last_err_fn();
    if (r.valid() && r.get_type() == sol::type::string)
        return r.get<std::string>();
    return {};
}

} // namespace

bool EnsureEnv()
{
    if (g_env_initialized)
        return true;
    if (g_init_attempted)
        return false;
    g_init_attempted = true;

    // 测试兼容模式：Lua 测试脚本使用 debug.traceback / dofile 等，需要完整标准库
    gb::lua_sandbox::SetTestCompat(true);

    // InitLua 内的 require("socket.core") / 入口脚本可能抛异常，
    // 但此时 _lua_() 的全部绑定已经注册完毕，main worker 仍可用。
    try
    {
        gb::WorkerManager::Instance()->InitMainWorker();
    }
    catch (const std::exception& e)
    {
        g_init_error = e.what();
        gb::log::Warn(std::source_location::current(), "[lua-test] InitMainWorker partial failure: {}", e.what());
    }
    catch (...)
    {
        g_init_error = "unknown exception during InitMainWorker";
        gb::log::Warn(std::source_location::current(), "[lua-test] InitMainWorker partial failure: unknown");
    }

    // 与 DefaultServerAssembly::OnPreInit 一致：把 Worker / 路由 / 定时器注入
    // 中间件，保证 NATS / etcd 回调投递回 main worker（无 ServerApp 的测试入口）
    gb::assembly::InstallMiddlewareRuntimeHooks();

    g_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (!g_worker)
    {
        g_init_error = "no main worker created";
        return false;
    }
    g_script = g_worker->GetScript();
    if (!g_script)
    {
        g_init_error = "main worker has no Lua state";
        return false;
    }

    // 注入单调毫秒时钟，供 framework.lua 的 wait_until / sleep 使用
    lua_State* L = g_script->lua_state();
    lua_pushcfunction(L, [](lua_State* state) -> int {
        lua_pushinteger(state, static_cast<lua_Integer>(NowMs()));
        return 1;
    });
    lua_setglobal(L, "_gb_test_now_ms");

    // 注入测试脚本根目录（tests/lua），供测试文件 dofile 公共库
    std::string root_dir = LuaRootDir().generic_string();
    lua_pushlstring(L, root_dir.data(), root_dir.size());
    lua_setglobal(L, "_gb_lua_root");

    // 注入外部服务连接配置：
    //   优先级 GB_TEST_* 进程环境变量 > resource/config/.env 的通用键 > lib/env.lua 的兜底值
    //   敏感信息与 C++ / Go 共用同一份 .env，脚本里不再写死具体机器 IP。
    gb::config::EnvMap dotenv;
    {
        const auto env_path = (LuaRootDir().parent_path().parent_path() /
                               "resource" / "config" / ".env").string();
        std::string env_err;
        (void)gb::config::ReadEnvFile(env_path, dotenv, env_err);
    }
    lua_newtable(L);
    auto set_env = [L, &dotenv](const char* key, const char* env_name, const char* dotenv_key) {
        const char* v = std::getenv(env_name);
        if (v != nullptr && *v != '\0')
        {
            lua_pushstring(L, v);
            lua_setfield(L, -2, key);
            return;
        }
        const auto it = dotenv.find(dotenv_key);
        if (it != dotenv.end() && !it->second.empty())
        {
            lua_pushstring(L, it->second.c_str());
            lua_setfield(L, -2, key);
        }
    };
    set_env("redis_host", "GB_TEST_REDIS_HOST", "GB_REDIS_HOST");
    set_env("redis_port", "GB_TEST_REDIS_PORT", "GB_REDIS_PORT");
    set_env("redis_password", "GB_TEST_REDIS_PASSWORD", "GB_REDIS_PASSWORD");
    set_env("redis_db", "GB_TEST_REDIS_DB", "GB_REDIS_DB");
    set_env("pg_host", "GB_TEST_PG_HOST", "GB_PG_HOST");
    set_env("pg_port", "GB_TEST_PG_PORT", "GB_PG_PORT");
    set_env("pg_user", "GB_TEST_PG_USER", "GB_PG_USER");
    set_env("pg_password", "GB_TEST_PG_PASSWORD", "GB_PG_PASSWORD");
    set_env("pg_database", "GB_TEST_PG_DATABASE", "GB_PG_DATABASE");
    set_env("mongo_host", "GB_TEST_MONGO_HOST", "GB_MONGO_HOST");
    set_env("mongo_port", "GB_TEST_MONGO_PORT", "GB_MONGO_PORT");
    set_env("mongo_user", "GB_TEST_MONGO_USER", "GB_MONGO_USER");
    set_env("mongo_password", "GB_TEST_MONGO_PASSWORD", "GB_MONGO_PASSWORD");
    set_env("mongo_auth_source", "GB_TEST_MONGO_AUTH_SOURCE", "GB_MONGO_AUTH_SOURCE");
    set_env("nats_url", "GB_TEST_NATS_URL", "GB_NATS_URL");
    set_env("etcd_url", "GB_TEST_ETCD_URL", "GB_ETCD_URL");
    lua_setglobal(L, "_gb_test_env");

    g_env_initialized = true;
    return true;
}

bool EnvInitialized()
{
    return g_env_initialized;
}

void ResetTestGlobals()
{
    if (!g_env_initialized)
        return;
    gb::WorkerManager::Instance()->ClearCurrentWorker();
    // 已创建的 main worker Lua state 在 EnsureEnv 时就打开了完整库，
    // 复位标志只影响后续新建的 Lua state，不影响 Lua 集成套件继续运行。
    gb::lua_sandbox::SetTestCompat(false);
}

FileResult RunFile(const std::string& path, int default_timeout_ms)
{
    FileResult res;
    res.path = path;

    if (!EnsureEnv())
    {
        res.load_error = "failed to initialize Lua test env: " + g_init_error;
        return res;
    }

    auto script = g_script;
    auto worker = g_worker;
    lua_State* L = script->lua_state();

    // 1. 加载框架（重置用例注册表）
    fs::path framework_path = LuaRootDir() / "framework.lua";
    LUA_TRACE("load framework: %s", framework_path.string().c_str());
    if (!LoadLuaFile(L, framework_path, res.load_error))
    {
        res.load_error = "load framework.lua failed: " + res.load_error;
        return res;
    }

    // 2. 加载测试脚本
    std::string file_err;
    LUA_TRACE("load test file: %s", path.c_str());
    if (!LoadLuaFile(L, fs::path(path), file_err))
    {
        res.load_error = file_err;
        return res;
    }

    // 3. 读取注册的用例列表
    LUA_TRACE("read luatest.tests");
    sol::table lt = (*script)["luatest"];
    if (!lt.valid())
    {
        res.load_error = "luatest table missing after loading framework";
        return res;
    }
    sol::table tests = lt["tests"];
    if (!tests.valid())
    {
        res.load_error = "luatest.tests table missing";
        return res;
    }

    const int count = static_cast<int>(tests.size());
    if (count <= 0)
    {
        res.load_error = "no tests registered in " + path;
        return res;
    }

    sol::protected_function begin_fn    = lt["_begin"];
    sol::protected_function step_fn     = lt["_step"];
    sol::protected_function abort_fn    = lt["_abort"];
    sol::protected_function last_err_fn = lt["_last_error"];
    if (!begin_fn.valid() || !step_fn.valid() || !abort_fn.valid())
    {
        res.load_error = "framework driver functions missing";
        return res;
    }

    LUA_TRACE("registered %d test(s)", count);
    for (int i = 1; i <= count; ++i)
    {
        sol::table item = tests[i];
        CaseResult cr;
        cr.name = item["name"].get<std::string>();
        LUA_TRACE("begin test %d: %s", i, cr.name.c_str());

        int         timeout_ms = default_timeout_ms;
        sol::object to_obj     = item["timeout_ms"];
        if (to_obj.get_type() == sol::type::number)
        {
            int v = to_obj.as<int>();
            if (v > 0)
                timeout_ms = v;
        }

        auto start     = Clock::now();
        auto last_pump = start;
        auto rr        = begin_fn(i);
        if (!rr.valid())
        {
            sol::error err = rr;
            cr.ok          = false;
            cr.message     = std::string("begin failed: ") + err.what();
            res.failed++;
            res.cases.push_back(std::move(cr));
            continue;
        }

        std::string status = rr.get<std::string>();
        LUA_TRACE("test %d status after begin: %s", i, status.c_str());
        bool        timed_out = false;

        while (status == "waiting")
        {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count() >= timeout_ms)
            {
                std::string reason = "test timeout after " + std::to_string(timeout_ms) + " ms";
                abort_fn(reason);
                cr.ok      = false;
                cr.message = reason;
                timed_out  = true;
                status     = "failed";
                break;
            }

            // 驱动主 Worker 队列：timer / Redis / PG / NATS / ETCD 回调都在这里执行。
            // 传入真实帧间隔，Worker::OnTick 依据累计时间驱动 TimerManager::Update。
            auto  pump_now = Clock::now();
            float dt       = std::chrono::duration<float>(pump_now - last_pump).count();
            last_pump      = pump_now;
            worker->ProcessFrame(dt);

            auto sr = step_fn();
            if (!sr.valid())
            {
                sol::error err = sr;
                cr.ok          = false;
                cr.message     = std::string("step failed: ") + err.what();
                status         = "failed";
                break;
            }
            status = sr.get<std::string>();
            if (status == "waiting")
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (status == "passed")
        {
            cr.ok = true;
        }
        else
        {
            cr.ok = false;
            if (!timed_out)
            {
                std::string err = LastLuaError(last_err_fn);
                if (!err.empty())
                    cr.message = err;
                else if (cr.message.empty())
                    cr.message = "test failed";
            }
        }

        LUA_TRACE("test %d final status: %s (ok=%d)", i, status.c_str(), cr.ok ? 1 : 0);
        if (cr.ok)
            res.passed++;
        else
            res.failed++;
        res.cases.push_back(std::move(cr));
    }

    return res;
}

std::vector<FileResult> RunDirectory(const std::string& dir, int default_timeout_ms)
{
    std::vector<FileResult> out;

    std::error_code          ec;
    std::vector<fs::path>    files;
    fs::directory_iterator it(fs::path(dir), ec);
    if (ec)
        return out;

    for (const auto& entry : it)
    {
        if (!entry.is_regular_file(ec))
            continue;
        if (entry.path().extension() == ".lua")
            files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    for (const auto& f : files)
        out.push_back(RunFile(f.string(), default_timeout_ms));

    return out;
}

void ShutdownEnv()
{
    if (!g_env_initialized)
        return;

    try
    {
        gb::NatsManager::Instance()->Disconnect();
    }
    catch (...)
    {
    }
    try
    {
        gb::EtcdManager::Instance()->Disconnect();
    }
    catch (...)
    {
    }
    try
    {
        ::CloseRedisPool();
    }
    catch (...)
    {
    }
    try
    {
        ::ClosePgConnection();
    }
    catch (...)
    {
    }
    try
    {
        // HTTP 路由桥把 Lua handler 存在进程级单例里，必须在 Lua state 仍存活时释放，
        // 否则静态析构阶段 sol::function 会析构到已销毁的 lua_State（退出时堆损坏）。
        gb::http::ClearHttpLuaBridges();
    }
    catch (...)
    {
    }
    try
    {
        // net.Listen / net.Register 的函数同样挂在 NetworkManager 的每槽位表与
        // 冻结快照里，必须在 Lua state 存活时清空，避免静态析构期访问坏 state。
        gb::NetworkManager::Instance()->ClearLuaRegistrations();
    }
    catch (...)
    {
    }
    try
    {
        gb::ProcessIoContext::Clear();
    }
    catch (...)
    {
    }
    // 最后一步：全局 Lua 引用都清完后，主动销毁 main worker 的 Lua state。
    // 本文件的 g_worker / g_script 与 WorkerManager 的 main_worker_ 都是进程级
    // shared_ptr，若留到静态析构期再释放，析构顺序不确定会踩到已销毁的 lua_State。
    g_worker.reset();
    g_script.reset();
    try
    {
        gb::WorkerManager::Instance()->ShutdownMainWorker();
    }
    catch (...)
    {
    }
}

} // namespace luatest
