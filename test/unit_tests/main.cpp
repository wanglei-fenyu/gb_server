/// unit_tests — 中间件集成测试入口（NATS / ETCD / Redis / PostgreSQL）。
///
/// 与 unit_test 不同，本工程不启动 App 帧循环，而是轻量初始化：
///   1. GbLog 日志（log4/unit_tests.log）
///   2. WorkerManager::InitMainWorker() — 创建 Main Worker + 注册全部 Lua 绑定
///      （InitLua 中 require("socket.core") 可能抛异常，但 _lua_() 绑定已注册完毕，
///       外部 try-catch 捕获即可，Worker 仍可用 —— 与 db_test/lua_test.cpp 相同模式）
///
/// 测试驱动模型（与 db_test/lua_test.cpp 一致）：
///   - 主线程即 main_worker（InitMainWorker 设置 tl_current_worker = main_worker_）
///   - NATS / ETCD / Redis / PG 的 Lua 回调经 Worker::Post 投递到 main_worker 队列
///   - 测试代码轮询 worker->ProcessFrame(0.f) 驱动回调执行
///   - C++ 侧 Redis/PG 走独立 io_context + 后台线程（IoEnv），回调直接执行
///   - ETCD 阻塞 gRPC 调用跑在 EtcdManager 自有的 asio::thread_pool 上
///     （不使用全局 ThreadPoolScheduler —— 那是游戏业务重型计算专用）

#define CATCH_CONFIG_RUNNER

// Catch2 必须先包含以识别 CATCH_CONFIG_RUNNER
#include <catch2/catch_all.hpp>

// Catch2 定义了 CHECK 宏，与项目 log.h 中的 CHECK 冲突。
// 取消 Catch2 的 CHECK 定义，使用项目自身的版本。
// 测试代码中请使用 REQUIRE 替代。
#ifdef CHECK
#undef CHECK
#endif

#include "log/log.h"
#include "worker/worker_manager.h"
#include "middleware/nats/nats_manager.h"
#include "middleware/etcd/etcd_manager.h"

#include <cstring>

int main(int argc, char* argv[])
{
    // ── 1. 日志初始化 ──
    GbLog gb_log;
    gb_log.Init("log4/unit_tests.log", 1024 * 1024 * 100, 10,
                GbLog::ASYNC, GbLog::CONSOLE_AND_FILE, GbLog::LEVEL_DEBUG);
    LOG_INFO("unit_tests starting, {} args", argc);

    // ── 2. Main Worker + Lua 绑定注册 ──
    //     InitLua 部分失败（如 LuaSocket 不可用）时绑定已注册、Worker 可用。
    try
    {
        gb::WorkerManager::Instance()->InitMainWorker();
    }
    catch (const std::exception& e)
    {
        LOG_WARN("WorkerManager InitMainWorker partial: {}", e.what());
    }

    // ── 3. 运行 Catch2 测试 ──
    int result = Catch::Session().run(argc, argv);

    // ── 4. 显式清理中间件连接 ──
    //    测试结束时（Lua state 仍存活）释放 TLS 中的 Lua 引用，
    //    避免静态析构阶段 thread_local sol::main_function 析构到已销毁的 Lua state。
    gb::NatsManager::Instance()->Disconnect();
    gb::EtcdManager::Instance()->Disconnect();

    return result;
}
