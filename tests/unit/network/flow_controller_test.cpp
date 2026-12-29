#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <memory>
#include <cstddef>
#include <string>
#include <deque>
#include <chrono>
#include <ikcp.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string_view>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdlib>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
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

import gb.net.stream;
import gb.test.common;

// ============================================================================
// tests/unit/network/flow_controller_test.cpp — FlowController 配额与背压暂停测试
// ============================================================================



using namespace testutil;

TEST_CASE("flow: 无限制模式恒定通过", "[unit][flow]")
{
    gb::FlowController fc(true, 0, true, 0);
    REQUIRE(fc.has_read_quota());
    REQUIRE(fc.has_write_quota());
    REQUIRE(fc.acquire_read_quota(100) > 0);
    REQUIRE(fc.acquire_write_quota(100) > 0);
    REQUIRE(fc.is_read_paused() == false);

    // 暂停后即使原配置是无限制，也应拒绝读配额并报告暂停
    fc.pause_read();
    REQUIRE(fc.is_read_paused());
    REQUIRE_FALSE(fc.has_read_quota());
    REQUIRE(fc.acquire_read_quota(1) <= 0);

    // 恢复后回到无限制
    fc.resume_read();
    REQUIRE_FALSE(fc.is_read_paused());
    REQUIRE(fc.has_read_quota());
    REQUIRE(fc.acquire_read_quota(100) > 0);
}

TEST_CASE("flow: 有限配额扣减、耗尽与充值", "[unit][flow]")
{
    gb::FlowController fc(false, 100, false, 50);
    REQUIRE(fc.has_read_quota());
    REQUIRE(fc.has_write_quota());

    // 第一次扣减返回旧配额（>0 成功）
    REQUIRE(fc.acquire_read_quota(60) == 100);
    REQUIRE(fc.has_read_quota());

    // 第二次扣减返回旧配额（40）
    REQUIRE(fc.acquire_read_quota(40) == 40);

    // 耗尽后再扣：返回非正数（失败）
    REQUIRE(fc.acquire_read_quota(1) <= 0);
    REQUIRE_FALSE(fc.has_read_quota());

    // 充值：失败时为欠债模式（上次失败把配额记为 -1），充值 30 后可用 29
    fc.recharge_read_quota(30);
    REQUIRE(fc.has_read_quota());
    REQUIRE(fc.acquire_read_quota(29) == 29);

    // 写配额同理
    REQUIRE(fc.acquire_write_quota(20) == 50);
    REQUIRE(fc.acquire_write_quota(30) == 30);
    REQUIRE(fc.acquire_write_quota(1) <= 0);
    fc.recharge_write_quota(10);
    REQUIRE(fc.has_write_quota());
}

TEST_CASE("flow: 背压暂停期间充值无效、恢复还原原配置", "[unit][flow]")
{
    gb::FlowController fc(false, 77, false, 33);

    fc.pause_read();
    REQUIRE(fc.is_read_paused());
    REQUIRE_FALSE(fc.has_read_quota());
    REQUIRE(fc.acquire_read_quota(1) <= 0);

    // 暂停期间充值不能把配额充正
    fc.recharge_read_quota(1000);
    REQUIRE_FALSE(fc.has_read_quota());
    REQUIRE(fc.acquire_read_quota(1) <= 0);

    // 重复 pause 不覆盖保存的原配置
    fc.pause_read();

    fc.resume_read();
    REQUIRE_FALSE(fc.is_read_paused());
    REQUIRE(fc.has_read_quota());
    // 恢复后配额应为暂停前的 77
    REQUIRE(fc.acquire_read_quota(77) == 77);

    // 未暂停时 resume 无副作用
    fc.resume_read();
    REQUIRE_FALSE(fc.is_read_paused());
}

TEST_CASE("flow: 并发扣减不会超发配额", "[unit][flow]")
{
    constexpr int kQuota = 10000;
    gb::FlowController fc(false, kQuota, false, kQuota);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 5000;
    std::atomic<int> success{0};
    std::vector<std::thread> workers;

    for (int t = 0; t < kThreads; ++t)
    {
        workers.emplace_back([&]() {
            for (int i = 0; i < kPerThread; ++i)
            {
                if (fc.acquire_read_quota(1) > 0)
                    success.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : workers)
        th.join();

    // 每次成功扣减 1，成功次数不能超过初始配额（允许临界最后一次看到正配额）
    REQUIRE(success.load() >= kQuota);
    REQUIRE(success.load() <= kQuota + kThreads);
}
