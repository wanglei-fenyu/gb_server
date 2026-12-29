#include <functional>
#include <memory>
#include <memory_resource>
#include <queue>
#include <unordered_map>
#include <asio.hpp>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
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
#include <condition_variable>
#include <optional>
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
#include <chrono>
#include <stdexcept>
#include <thread>
#include <vector>
#include <cstdint>

import gb.base.timer;
import gb.test.common;

// ============================================================================
// tests/unit/timer/timer_test.cpp — TimerManager 调度 / 循环 / 取消 / 异常隔离测试
// ============================================================================



using namespace testutil;

namespace
{
void SleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
} // namespace

TEST_CASE("timer: 一次性定时器到期触发一次", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> fired{0};

    const int64_t id = mgr.RegisterTimer(30, [&]() { fired.fetch_add(1); });
    REQUIRE(id > 0);
    REQUIRE(mgr.GetTimer(id) != nullptr);

    // 未到期不触发
    mgr.Update();
    REQUIRE(fired.load() == 0);

    SleepMs(50);
    mgr.Update();
    REQUIRE(fired.load() == 1);

    // 已触发的一次性定时器不应再次触发，且已从表中移除
    SleepMs(20);
    mgr.Update();
    REQUIRE(fired.load() == 1);
    REQUIRE(mgr.GetTimer(id) == nullptr);
}

TEST_CASE("timer: 循环定时器多次触发，取消后停止", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> fired{0};

    const int64_t id = mgr.RegisterTimer(15, [&]() { fired.fetch_add(1); }, true);
    REQUIRE(id > 0);

    for (int i = 0; i < 5; ++i)
    {
        SleepMs(25);
        mgr.Update();
    }
    REQUIRE(fired.load() >= 2);

    const int before = fired.load();
    mgr.UnRegisterTimer(id);
    SleepMs(40);
    mgr.Update();
    REQUIRE(fired.load() == before); // 取消后不再触发
    REQUIRE(mgr.GetTimer(id) == nullptr);
}

TEST_CASE("timer: 系统定时器正常触发", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> fired{0};

    const int64_t id = mgr.RegisterSystemTimer(20, [&]() { fired.fetch_add(1); });
    REQUIRE(id > 0);

    SleepMs(40);
    mgr.Update();
    REQUIRE(fired.load() == 1);
}

TEST_CASE("timer: 同一帧内多计时器按到期先后触发", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::vector<int> order;

    mgr.RegisterTimer(40, [&]() { order.push_back(3); });
    mgr.RegisterTimer(10, [&]() { order.push_back(1); });
    mgr.RegisterTimer(25, [&]() { order.push_back(2); });

    SleepMs(60);
    mgr.Update();

    REQUIRE(order == std::vector<int>{1, 2, 3});
}

TEST_CASE("timer: 回调抛异常不会逃逸且不影响其它定时器", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> after_ok{0};

    mgr.RegisterTimer(10, []() { throw std::runtime_error("boom"); });
    mgr.RegisterTimer(12, [&]() { after_ok.fetch_add(1); });

    SleepMs(40);
    REQUIRE_NOTHROW(mgr.Update());
    REQUIRE(after_ok.load() == 1);

    // 系统定时器同样隔离异常
    mgr.RegisterSystemTimer(10, []() { throw 42; });
    mgr.RegisterSystemTimer(12, [&]() { after_ok.fetch_add(1); });
    SleepMs(40);
    REQUIRE_NOTHROW(mgr.Update());
    REQUIRE(after_ok.load() == 2);
}

TEST_CASE("timer: 关闭模式下拒绝新定时器并取消未到期定时器", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> fired{0};

    mgr.RegisterTimer(100, [&]() { fired.fetch_add(1); });
    REQUIRE_FALSE(mgr.IsShuttingDown());

    mgr.EnterShutdownMode();
    REQUIRE(mgr.IsShuttingDown());

    REQUIRE(mgr.RegisterTimer(10, [&]() {}) == -1);
    REQUIRE(mgr.RegisterSystemTimer(10, [&]() {}) == -1);

    SleepMs(130);
    mgr.Update();
    REQUIRE(fired.load() == 0); // 未到期定时器已取消
}

TEST_CASE("timer: 未到期 GetTimer 可查询剩余时间", "[unit][timer]")
{
    gb::TimerManager mgr;
    mgr.RegisterTimer(5000, []() {});
    auto* timer = mgr.GetTimer(1);
    REQUIRE(timer != nullptr);
    REQUIRE(timer->Id() == 1);
    REQUIRE_FALSE(timer->IsExpired());
    REQUIRE(timer->RemainingTime() > 0);
    REQUIRE(timer->DurationTime() == 5000);
    REQUIRE(timer->IsLoop() == false);
}

TEST_CASE("timer: 按归属标签清理某代脚本定时器", "[unit][timer]")
{
    gb::TimerManager mgr;
    std::atomic<int> fired_a{0};
    std::atomic<int> fired_b{0};
    std::atomic<int> fired_cpp{0};

    const int64_t id_a = mgr.RegisterTimer(10, [&]() { fired_a.fetch_add(1); }, false, 100);
    const int64_t id_b = mgr.RegisterTimer(10, [&]() { fired_b.fetch_add(1); }, false, 200);
    const int64_t id_c = mgr.RegisterSystemTimer(10, [&]() { fired_cpp.fetch_add(1); }, false, 0);
    REQUIRE(id_a > 0);
    REQUIRE(id_b > 0);
    REQUIRE(id_c > 0);

    REQUIRE(mgr.GetTimer(id_a)->Owner() == 100);
    REQUIRE(mgr.GetTimer(id_b)->Owner() == 200);

    // 清理第 100 代脚本定时器：只取消归属 100 的，C++ 侧(0)与另一代(200)不受影响
    REQUIRE(mgr.UnRegisterTimersByOwner(100) == 1);
    REQUIRE(mgr.UnRegisterTimersByOwner(0) == 0); // owner=0 永不批量清理

    SleepMs(30);
    mgr.Update();
    REQUIRE(fired_a.load() == 0);
    REQUIRE(fired_b.load() == 1);
    REQUIRE(fired_cpp.load() == 1);
}
