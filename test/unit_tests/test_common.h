#pragma once
/// =====================================================================
/// unit_tests 共享测试辅助
///
/// 提供：
///   - 服务端点常量（NATS / ETCD / Redis / PostgreSQL）
///   - Lua 测试脚本路径定位（script/unit_tests/<name>.lua，绝对路径）
///   - Lua 测试驱动：加载脚本 → 调用 test_* 函数 → 轮询 ProcessFrame
///     直到状态表 .done == true（与 db_test/lua_test.cpp 相同模式）
///   - IoEnv：独立 io_context + 后台线程（Redis / PG 的 C++ 连接使用）
///   - WaitValue / WaitDone：async_simple Promise/Future 桥接
///   - WaitWorkerFlag：原子标志 + ProcessFrame 轮询（NATS / ETCD 回调投递
///     到 main_worker 队列，需轮询驱动）
/// =====================================================================

#include <catch2/catch_all.hpp>

#ifdef CHECK
#undef CHECK
#endif

#include "define/define.h"
#include "log/log.h"
#include "worker/worker_manager.h"
#include "script/script.h"

#include <async_simple/Future.h>
#include <async_simple/Promise.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace unit_test
{

// ── 服务端点 ────────────────────────────────────────────────────────
inline constexpr const char* kNatsUrl = "nats://192.168.31.186:4222";
inline constexpr const char* kEtcdUrl = "http://192.168.31.186:2379";

inline constexpr const char* kRedisHost   = "192.168.31.186";
inline constexpr uint16_t    kRedisPort   = 6379;
inline constexpr const char* kRedisPwd    = "fengyu";
inline constexpr uint32_t    kRedisDb     = 0;

inline constexpr const char* kPgHost     = "192.168.31.186";
inline constexpr uint16_t    kPgPort     = 5432;
inline constexpr const char* kPgUser     = "fys";
inline constexpr const char* kPgPwd      = "fengyu";
inline constexpr const char* kPgDatabase = "mydb";

// ── Lua 测试脚本路径 ────────────────────────────────────────────────
// __FILE__ = test/unit_tests/test_common.h → 上三层到项目根 → script/unit_tests/
inline std::filesystem::path lua_script_path(const std::string& name)
{
    namespace fs = std::filesystem;
    return fs::absolute(
        fs::path(__FILE__).parent_path()  // test/unit_tests/
            .parent_path()                // test/
            .parent_path()                // <project_root>
        / "script" / "unit_tests" / name);
}

// ── 测试环境（缓存 main worker + Lua 状态）──────────────────────────
struct TestEnv
{
    gb::WorkerPtr              worker;
    std::shared_ptr<Script>    script;
    bool                       ready{false};

    static TestEnv& Instance()
    {
        static TestEnv env;
        return env;
    }

    /// 获取 main worker 及其 Lua 状态（main.cpp 已调用 InitMainWorker）。
    /// 幂等；不可用时抛异常使测试失败。
    void EnsureReady()
    {
        if (ready)
            return;
        worker = gb::WorkerManager::Instance()->GetMainWorker();
        if (!worker)
            throw std::runtime_error("no main worker created");
        script = worker->GetScript();
        if (!script)
            throw std::runtime_error("worker has no Lua state");
        ready = true;
    }
};

/// 以绝对路径加载 Lua 测试脚本到 main_worker 的 Lua 状态。
inline void load_lua_script(const std::string& name)
{
    auto& env = TestEnv::Instance();
    env.EnsureReady();
    auto path = lua_script_path(name);
    LOG_INFO("[unit_tests] loading Lua script: {}", path.string());
    env.script->Load(path.string());
}

/// 轮询 ProcessFrame 直到 state_tbl.done == true 或超时。
inline bool wait_for_done(const std::string& tbl, int timeout_ms)
{
    auto& env = TestEnv::Instance();
    env.EnsureReady();
    auto start = std::chrono::steady_clock::now();
    while (true)
    {
        env.worker->ProcessFrame(0.f);

        sol::object done_obj = (*env.script)[tbl]["done"];
        if (done_obj.is<bool>() && done_obj.as<bool>())
            return true;

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed > timeout_ms)
            return false;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

/// 调用 Lua test_* 函数，等待回调完成，返回测试是否通过。
inline bool run_lua_test(const std::string& label,
                         const std::string& func_name,
                         const std::string& state_tbl,
                         int timeout_ms = 5000)
{
    auto& env = TestEnv::Instance();
    env.EnsureReady();

    auto fn = env.script->get<sol::protected_function>(func_name);
    if (!fn.valid())
    {
        FAIL(label << ": function '" << func_name << "' not found in Lua state");
        return false;
    }

    auto result = fn();
    if (!result.valid())
    {
        sol::error err = result;
        FAIL(label << ": lua call error: " << err.what());
        return false;
    }

    if (!wait_for_done(state_tbl, timeout_ms))
    {
        FAIL(label << ": timeout (" << timeout_ms << "ms) waiting for callback");
        return false;
    }

    sol::object state_obj = (*env.script)[state_tbl];
    std::string msg;
    bool        ok = false;
    if (state_obj.is<sol::table>())
    {
        sol::table state      = state_obj.as<sol::table>();
        ok                   = state["ok"].get_or(false);
        msg                  = state["msg"].get_or(std::string());
    }
    else
    {
        msg = "state table '" + state_tbl + "' not found in Lua";
    }
    INFO(label << ": " << (msg.empty() ? (ok ? "ok" : "FAILED") : msg));
    REQUIRE(ok);
    return ok;
}

// ── IoEnv：独立 io_context + 后台线程 ───────────────────────────────
// Redis / PG 的 C++ 连接需要 io_context 被某个线程运行。
struct IoEnv
{
    Asio::io_context                                           io_ctx;
    Asio::executor_work_guard<Asio::io_context::executor_type> guard;
    std::thread                                                thread;

    IoEnv() : guard(Asio::make_work_guard(io_ctx))
            , thread([this]() { io_ctx.run(); }) {}

    ~IoEnv()
    {
        guard.reset();
        if (thread.joinable())
            thread.join();
    }

    IoEnv(const IoEnv&) = delete;
    IoEnv& operator=(const IoEnv&) = delete;
};

// ── Promise/Future 桥接 ─────────────────────────────────────────────
// 用法（回调在 IO 线程直接执行时）：
//   auto val = WaitValue<std::string>([](auto cb) { conn.AsyncGet(key, cb); });
template <typename T>
T WaitValue(const std::function<void(std::function<void(T)>)>& setup)
{
    async_simple::Promise<T> p;
    auto f = p.getFuture();
    setup([p = std::move(p)](T val) mutable { p.setValue(std::move(val)); });
    return std::move(f).get();
}

inline void WaitDone(const std::function<void(std::function<void()>)>& setup)
{
    async_simple::Promise<void> p;
    auto f = p.getFuture();
    setup([p = std::move(p)]() mutable { p.setValue(); });
    std::move(f).get();
}

// ── Worker 回调等待 ─────────────────────────────────────────────────
// NATS / ETCD 的异步回调经 Worker::Post 投递到 main_worker 队列，
// 必须轮询 ProcessFrame 才会执行。flag 在回调内置位。
inline bool WaitWorkerFlag(gb::WorkerPtr worker, const std::atomic<bool>& flag,
                           int timeout_ms = 5000)
{
    auto start = std::chrono::steady_clock::now();
    while (!flag.load(std::memory_order_acquire))
    {
        if (worker)
            worker->ProcessFrame(0.f);

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed > timeout_ms)
            return false;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace unit_test
