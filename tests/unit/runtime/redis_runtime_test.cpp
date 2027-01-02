#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

import gb.runtime.redis;

TEST_CASE("redis runtime: init/close 生命周期（连不上不阻塞，GetConnection 返回空）", "[unit][redis_runtime]")
{
    auto& runtime = gb::RedisRuntime::Instance();
    runtime.Release();
    REQUIRE_FALSE(runtime.IsInitialized());
    REQUIRE(runtime.GetConnection() == nullptr);
    REQUIRE(runtime.Pool() == nullptr);

    asio::io_context io;
    RedisConfig      cfg;
    cfg.host       = "127.0.0.1";
    cfg.port       = 1; // 无监听端口：建连在后台异步失败，Init 不应等待/阻塞
    cfg.pool_size  = 1;
    cfg.timeout_ms = 100;
    std::string err;
    REQUIRE(runtime.Init(cfg, io, err));
    CHECK(runtime.IsInitialized());
    CHECK(runtime.GetConnection() == nullptr); // 尚未建连成功 → 调用方按依赖不可用处理
    RedisConnectionPool* pool = runtime.Pool();
    REQUIRE(pool != nullptr);

    runtime.Close();
    CHECK_FALSE(runtime.IsInitialized());
    CHECK(runtime.GetConnection() == nullptr);
    CHECK(runtime.Pool() == nullptr);
    // 停服阶段 1 之后、阶段 4 Release 之前：仍持有原始池指针的组件必须能安全访问
    // （旧实现 Close 即销毁池，此处是 use-after-free）。
    CHECK(pool->Size() == 0);
    CHECK_FALSE(pool->IsHealthy());
    CHECK(pool->GetConnection() == nullptr);
    runtime.Close(); // 幂等
    runtime.Release(); // 停服阶段 4：真正销毁保留的池与连接
    runtime.Release(); // 幂等

    // InitFromConfig 在非 ServerApp 环境（无 ProcessIoContext）应报明确错误而不是崩溃
    err.clear();
    CHECK_FALSE(runtime.InitFromConfig(err));
    CHECK_FALSE(err.empty());
    CHECK_FALSE(runtime.IsInitialized());
}

TEST_CASE("redis runtime: Close 取消重连定时器，IO 线程可退出（不阻塞停服）", "[unit][redis_runtime]")
{
    auto& runtime = gb::RedisRuntime::Instance();
    runtime.Release();

    asio::io_context    io;
    auto                guard = asio::make_work_guard(io);
    std::atomic<bool>   exited{false};
    std::thread         io_thread([&io, &exited]() {
        io.run();
        exited.store(true);
    });

    RedisConfig cfg;
    cfg.host       = "127.0.0.1";
    cfg.port       = 1; // 建连失败 → 连接启用自动重连并登记退避定时器
    cfg.pool_size  = 1;
    cfg.timeout_ms = 50;
    std::string err;
    REQUIRE(runtime.Init(cfg, io, err));
    RedisConnectionPool* pool = runtime.Pool();
    REQUIRE(pool != nullptr);

    // 等待首次建连失败并进入自动重连，再模拟停服阶段 1 的 Close。
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    REQUIRE_FALSE(pool->IsHealthy());

    runtime.Close();
    CHECK(pool->Size() == 0); // 池对象仍存活到 Release
    guard.reset();            // 已无 work guard：若重连定时器未取消，io.run() 不会退出

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!exited.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool threadExited = exited.load();
    if (!threadExited)
        io.stop(); // 兜底避免测试挂死；断言仍会失败
    io_thread.join();
    CHECK(threadExited);

    // IO 线程已停止：Release 销毁连接时不会等待析构屏障。
    runtime.Release();
    CHECK(runtime.Pool() == nullptr);
}
