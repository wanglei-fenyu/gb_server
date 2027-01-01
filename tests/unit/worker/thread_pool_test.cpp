#include <functional>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <concurrentqueue.h>
#include <condition_variable>
#include <mutex>
#include <unordered_set>
#include <future>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <utility>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <asio.hpp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <climits>
#include <iostream>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <string>

import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/worker/thread_pool_test.cpp — ThreadPool 执行 / 并发 / 停止测试
// ============================================================================



using namespace testutil;

TEST_CASE("threadpool: 初始化后执行任务并识别线程归属", "[unit][threadpool]")
{
    gb::ThreadPool pool;
    pool.Init(2);
    REQUIRE(pool.ThreadCount() == 2);
    REQUIRE_FALSE(pool.IsThreadPoolThread());
    REQUIRE(pool.PendingCount() == 0);

    constexpr int kTasks = 200;
    std::atomic<int> completed{0};
    std::atomic<int> on_pool_thread{0};

    for (int i = 0; i < kTasks; ++i)
    {
        pool.Execute([&]() {
            if (pool.IsThreadPoolThread())
                on_pool_thread.fetch_add(1, std::memory_order_relaxed);
            completed.fetch_add(1, std::memory_order_release);
        });
    }

    REQUIRE(WaitUntil([&]() { return completed.load(std::memory_order_acquire) == kTasks; }, 5000));
    REQUIRE(completed.load() == kTasks);
    REQUIRE(on_pool_thread.load() == kTasks);

    pool.Stop();
    REQUIRE(pool.ThreadCount() == 0);
}

TEST_CASE("threadpool: Stop 之后的任务被丢弃且不崩溃", "[unit][threadpool]")
{
    gb::ThreadPool pool;
    pool.Init(1);
    pool.Stop();

    std::atomic<int> ran{0};
    pool.Execute([&]() { ran.fetch_add(1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(ran.load() == 0);

    // 可重复初始化 / 停止
    pool.Init(1);
    REQUIRE(pool.ThreadCount() == 1);
    std::atomic<int> ran2{0};
    pool.Execute([&]() { ran2.fetch_add(1); });
    REQUIRE(WaitUntil([&]() { return ran2.load() == 1; }, 3000));
    pool.Stop();
}

TEST_CASE("threadpool: 并发投递任务全部完成", "[unit][threadpool]")
{
    gb::ThreadPool pool;
    pool.Init(4);

    constexpr int kProducers = 4;
    constexpr int kPerProducer = 250;
    std::atomic<int> completed{0};

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&, p]() {
            for (int i = 0; i < kPerProducer; ++i)
            {
                pool.Execute([&, p, i]() {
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
    pool.Stop();
}

TEST_CASE("threadpool: 配置关闭时不启动，投递被丢弃并计入指标", "[unit][threadpool]")
{
    gb::metrics::Registry reg;
    gb::ThreadPool pool(reg);
    pool.Init(0);
    REQUIRE(pool.ThreadCount() == 0);
    REQUIRE(reg.GaugeValue("gb_thread_pool_enabled") == Catch::Approx(0.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_threads") == Catch::Approx(0.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_pending_tasks") == Catch::Approx(0.0));

    std::atomic<int> ran{0};
    pool.Execute([&]() { ran.fetch_add(1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(ran.load() == 0);
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_discarded_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_submitted_total") == Catch::Approx(0.0));
}

TEST_CASE("threadpool: 按配置线程数上报投递/执行/耗时/积压指标", "[unit][threadpool]")
{
    gb::metrics::Registry reg;
    gb::ThreadPool pool(reg);
    pool.Init(2);
    REQUIRE(reg.GaugeValue("gb_thread_pool_enabled") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_threads") == Catch::Approx(2.0));

    constexpr int kTasks = 50;
    std::atomic<int> done{0};
    for (int i = 0; i < kTasks; ++i)
        pool.Execute([&]() { done.fetch_add(1, std::memory_order_release); });
    REQUIRE(WaitUntil([&]() { return done.load(std::memory_order_acquire) == kTasks; }, 5000));
    // 任务体返回后 RunTask 才更新指标（含 pending gauge），等指标落定再断言，避免竞态。
    REQUIRE(WaitUntil([&]() {
        return reg.CounterValue("gb_thread_pool_tasks_executed_total") == kTasks &&
               reg.GaugeValue("gb_thread_pool_pending_tasks") == 0.0;
    }, 5000));

    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_submitted_total") == Catch::Approx(kTasks));
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_executed_total") == Catch::Approx(kTasks));
    REQUIRE(reg.HistogramCount("gb_thread_pool_task_duration_seconds") == Catch::Approx(kTasks));
    REQUIRE(reg.GaugeValue("gb_thread_pool_pending_tasks") == Catch::Approx(0.0));
    const std::string out = reg.Render();
    REQUIRE(out.find("# HELP gb_thread_pool_enabled") != std::string::npos);
    REQUIRE(out.find("gb_thread_pool_task_duration_seconds") != std::string::npos);

    pool.Stop();
    REQUIRE(reg.GaugeValue("gb_thread_pool_enabled") == Catch::Approx(0.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_threads") == Catch::Approx(0.0));
    std::atomic<int> ran{0};
    pool.Execute([&]() { ran.fetch_add(1); });
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_discarded_total") == Catch::Approx(1.0));
}
