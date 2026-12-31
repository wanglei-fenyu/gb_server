#include <asio.hpp>
#include <string>

#include <catch2/catch_test_macros.hpp>

import gb.middleware.redis;

TEST_CASE("redis runtime: init/close 生命周期（连不上不阻塞，GetConnection 返回空）", "[unit][redis_runtime]")
{
    auto& runtime = gb::RedisRuntime::Instance();
    runtime.Close();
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
    REQUIRE(runtime.Pool() != nullptr);

    runtime.Close();
    CHECK_FALSE(runtime.IsInitialized());
    CHECK(runtime.GetConnection() == nullptr);
    CHECK(runtime.Pool() == nullptr);
    runtime.Close(); // 幂等

    // InitFromConfig 在非 ServerApp 环境（无 ProcessIoContext）应报明确错误而不是崩溃
    err.clear();
    CHECK_FALSE(runtime.InitFromConfig(err));
    CHECK_FALSE(err.empty());
    CHECK_FALSE(runtime.IsInitialized());
}
