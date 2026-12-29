#include "gb_base_prelude.h"
import gb.net.base;

// ============================================================================
// tests/unit/network/rpc/rpc_timer_pool_test.cpp — IO 线程 timer 池
// ============================================================================
#include "common/test_common.h"

#include "network/rpc/rpc_timer_pool.h"

#include <thread>

TEST_CASE("rpc_timer_pool: Acquire/Release/PreWarm 计数", "[unit][rpc][timerpool]")
{
    Asio::io_context io;
    auto pool = std::make_shared<gb::RpcTimerPool>();
    REQUIRE(pool->GetPoolSize() == 0);
    REQUIRE(pool->GetInUseCount() == 0);

    auto h1 = pool->Acquire(io);
    REQUIRE(h1 != nullptr);
    REQUIRE(h1->ios == &io);
    REQUIRE(h1->id == 0);
    REQUIRE(pool->GetPoolSize() == 1);
    REQUIRE(pool->GetInUseCount() == 1);

    auto h2 = pool->Acquire(io);
    REQUIRE(h2->id == 1);
    REQUIRE(pool->GetPoolSize() == 2);
    REQUIRE(pool->GetInUseCount() == 2);

    pool->Release(h1);
    REQUIRE(pool->GetInUseCount() == 1);
    REQUIRE(pool->GetPoolSize() == 2); // 池大小不减

    // 复用归还的 timer，id 递增、ios 更新
    Asio::io_context io2;
    auto h3 = pool->Acquire(io2);
    REQUIRE(h3 != nullptr);
    REQUIRE(h3->ios == &io2);
    REQUIRE(h3->id == 2);
    REQUIRE(pool->GetPoolSize() == 2); // 复用不新增
    REQUIRE(pool->GetInUseCount() == 2);

    pool->Release(nullptr); // 空句柄安全
    REQUIRE(pool->GetInUseCount() == 2);
    pool->Release(h2);
    pool->Release(h3);
    REQUIRE(pool->GetInUseCount() == 0);

    pool->PreWarm(io, 3);
    REQUIRE(pool->GetPoolSize() == 5);
    for (int i = 0; i < 3; ++i)
    {
        auto h = pool->Acquire(io);
        REQUIRE(h != nullptr);
        pool->Release(h);
    }
    REQUIRE(pool->GetPoolSize() == 5);
    REQUIRE(pool->GetInUseCount() == 0);
}

TEST_CASE("rpc_timer_pool: 每线程独立 thread_local 池", "[unit][rpc][timerpool]")
{
    auto* main_pool = &gb::GetCurrentThreadTimerPool();
    REQUIRE(*main_pool != nullptr);
    REQUIRE(&gb::GetCurrentThreadTimerPool() == main_pool);

    gb::RpcTimerPoolPtr* other = nullptr;
    std::thread t([&] { other = &gb::GetCurrentThreadTimerPool(); REQUIRE(*other != nullptr); });
    t.join();
    REQUIRE(other != main_pool);
}
