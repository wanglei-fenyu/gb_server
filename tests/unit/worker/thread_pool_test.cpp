// ============================================================================
// tests/unit/worker/thread_pool_test.cpp — ThreadPool 执行 / 并发 / 停止测试
// ============================================================================
#include "common/test_common.h"

#include "worker/thread_pool.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace testutil;

TEST_CASE("threadpool: 初始化后执行任务并识别线程归属", "[unit][threadpool]")
{
    auto* pool = gb::ThreadPool::Instance();
    pool->Init(2);
    REQUIRE(pool->ThreadCount() == 2);
    REQUIRE_FALSE(pool->IsThreadPoolThread());
    REQUIRE(pool->PendingCount() == 0);

    constexpr int kTasks = 200;
    std::atomic<int> completed{0};
    std::atomic<int> on_pool_thread{0};

    for (int i = 0; i < kTasks; ++i)
    {
        pool->Execute([&]() {
            if (pool->IsThreadPoolThread())
                on_pool_thread.fetch_add(1, std::memory_order_relaxed);
            completed.fetch_add(1, std::memory_order_release);
        });
    }

    REQUIRE(WaitUntil([&]() { return completed.load(std::memory_order_acquire) == kTasks; }, 5000));
    REQUIRE(completed.load() == kTasks);
    REQUIRE(on_pool_thread.load() == kTasks);

    pool->Stop();
    REQUIRE(pool->ThreadCount() == 0);
}

TEST_CASE("threadpool: Stop 之后的任务被丢弃且不崩溃", "[unit][threadpool]")
{
    auto* pool = gb::ThreadPool::Instance();
    pool->Init(1);
    pool->Stop();

    std::atomic<int> ran{0};
    pool->Execute([&]() { ran.fetch_add(1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(ran.load() == 0);

    // 可重复初始化 / 停止
    pool->Init(1);
    REQUIRE(pool->ThreadCount() == 1);
    std::atomic<int> ran2{0};
    pool->Execute([&]() { ran2.fetch_add(1); });
    REQUIRE(WaitUntil([&]() { return ran2.load() == 1; }, 3000));
    pool->Stop();
}

TEST_CASE("threadpool: 并发投递任务全部完成", "[unit][threadpool]")
{
    auto* pool = gb::ThreadPool::Instance();
    pool->Init(4);

    constexpr int kProducers = 4;
    constexpr int kPerProducer = 250;
    std::atomic<int> completed{0};

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&, p]() {
            for (int i = 0; i < kPerProducer; ++i)
            {
                pool->Execute([&, p, i]() {
                    // 简单计算，验证多线程并行执行无数据竞争
                    volatile int x = p + i;
                    (void)x;
                    completed.fetch_add(1, std::memory_order_release);
                });
            }
        });
    }
    for (auto& t : producers)
        t.join();

    REQUIRE(WaitUntil(
        [&]() { return completed.load(std::memory_order_acquire) == kProducers * kPerProducer; },
        10000));
    pool->Stop();
}
