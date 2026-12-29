#include <condition_variable>
#include <csignal>
#include <functional>
#include <memory>
#include <mutex>
#include <asio.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <thread>
#include <vector>
#include <chrono>

import gb.base.ctrl;
import gb.test.common;

// ============================================================================
// tests/unit/ctrl/shutdown_test.cpp — ShutdownManager 阶段推进与回调测试
// ============================================================================



using namespace testutil;
using Phase = gb::ShutdownManager::ShutdownPhase;

TEST_CASE("shutdown: 初始状态与阶段查询", "[unit][shutdown]")
{
    gb::ShutdownManager mgr;
    REQUIRE(mgr.GetPhase() == Phase::Normal);
    REQUIRE_FALSE(mgr.IsShuttingDown());
    REQUIRE(mgr.IsInPhase(Phase::Normal));
}

TEST_CASE("shutdown: Shutdown 触发回调并按阶段推进到 Done", "[unit][shutdown]")
{
    gb::ShutdownManager mgr;
    std::vector<Phase> transitions;
    std::atomic<int> cleanup_calls{0};

    mgr.Initialize(
        [&](Phase p) {
            transitions.push_back(p);
            mgr.NextPhase();
        }, // stop io
        [&](Phase p) {
            transitions.push_back(p);
            mgr.NextPhase(); // 在回调中推进下一阶段（测试重入保护）
        },
        [&](Phase p) {
            transitions.push_back(p);
            mgr.NextPhase();
        },
        [&](Phase p) {
            transitions.push_back(p);
            cleanup_calls.fetch_add(1);
            mgr.NextPhase();
        });

    std::atomic<bool> waited{false};
    std::thread waiter([&]() { waited.store(mgr.WaitForShutdown(5000)); });

    mgr.Shutdown(); // 回调链一次推进完所有阶段直到 Done
    REQUIRE(mgr.IsShuttingDown());

    waiter.join();
    REQUIRE(waited.load());
    REQUIRE(cleanup_calls.load() == 1);
    REQUIRE(mgr.GetPhase() == Phase::Done);
    REQUIRE(mgr.IsInPhase(Phase::Done));

    // 回调顺序：StoppingIO, CompletingTimers, ProcessingTasks, Cleaning
    REQUIRE(transitions.size() == 4);
    REQUIRE(transitions[0] == Phase::StoppingIO);
    REQUIRE(transitions[1] == Phase::CompletingTimers);
    REQUIRE(transitions[2] == Phase::ProcessingTasks);
    REQUIRE(transitions[3] == Phase::Cleaning);
}

TEST_CASE("shutdown: 手动 NextPhase 逐步推进", "[unit][shutdown]")
{
    gb::ShutdownManager mgr;
    mgr.Initialize([](Phase) {}, [](Phase) {}, [](Phase) {}, [](Phase) {});

    mgr.Shutdown();
    REQUIRE(mgr.GetPhase() == Phase::StoppingIO);

    mgr.NextPhase();
    REQUIRE(mgr.GetPhase() == Phase::CompletingTimers);

    mgr.NextPhase();
    REQUIRE(mgr.GetPhase() == Phase::ProcessingTasks);

    mgr.NextPhase();
    REQUIRE(mgr.GetPhase() == Phase::Cleaning);

    mgr.NextPhase();
    REQUIRE(mgr.GetPhase() == Phase::Done);
}

TEST_CASE("shutdown: ForceShutdown 直接进入 Done 并唤醒等待者", "[unit][shutdown]")
{
    gb::ShutdownManager mgr;
    std::atomic<bool> done{false};

    std::thread waiter([&]() {
        done.store(mgr.WaitForShutdown(5000));
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    mgr.ForceShutdown();
    waiter.join();

    REQUIRE(done.load());
    REQUIRE(mgr.GetPhase() == Phase::Done);
}

TEST_CASE("shutdown: 重复 Shutdown 幂等且 WaitForShutdown 带超时", "[unit][shutdown]")
{
    gb::ShutdownManager mgr;
    int stop_calls = 0;
    mgr.Initialize([&](Phase) { ++stop_calls; }, [](Phase) {}, [](Phase) {}, [](Phase) {});

    mgr.Shutdown();
    mgr.Shutdown();
    mgr.Shutdown();
    REQUIRE(stop_calls == 1);
    REQUIRE(mgr.GetPhase() == Phase::StoppingIO);

    // 未推进到 Done 时，带超时的等待返回 false
    REQUIRE_FALSE(mgr.WaitForShutdown(50));
}
