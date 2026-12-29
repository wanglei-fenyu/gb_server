#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <asio.hpp>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <climits>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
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
#include <cstdint>
#include <thread>
#include <vector>

import gb.base.misc;
import gb.test.common;

// ============================================================================
// tests/unit/misc/atomic_test.cpp — misc/atomic.h 原子工具全量契约
// ============================================================================



namespace
{
using namespace testutil;
}

TEST_CASE("atomic: 增减与返回旧值语义", "[unit][atomic]")
{
    std::atomic<int> n{0};

    gb::atomic_inc(&n);
    REQUIRE(n.load() == 1);
    gb::atomic_dec(&n);
    REQUIRE(n.load() == 0);

    REQUIRE(gb::atomic_add_ret_old(&n, 5) == 0);
    REQUIRE(n.load() == 5);
    REQUIRE(gb::atomic_inc_ret_old(&n) == 5);
    REQUIRE(n.load() == 6);
    REQUIRE(gb::atomic_dec_ret_old(&n) == 6);
    REQUIRE(n.load() == 5);

    gb::atomic_add(&n, 3);
    REQUIRE(n.load() == 8);
    gb::atomic_sub(&n, 2);
    REQUIRE(n.load() == 6);
    gb::atomic_add(&n, -6);
    REQUIRE(n.load() == 0);
}

TEST_CASE("atomic: 64 位变体在 int64_t 上等价", "[unit][atomic]")
{
    std::atomic<int64_t> n{0};
    REQUIRE(gb::atomic_add_ret_old64(&n, int64_t{7}) == 0);
    REQUIRE(n.load() == 7);
    REQUIRE(gb::atomic_inc_ret_old64(&n) == 7);
    REQUIRE(n.load() == 8);
    REQUIRE(gb::atomic_dec_ret_old64(&n) == 8);
    REQUIRE(n.load() == 7);
    gb::atomic_inc(&n);
    REQUIRE(n.load() == 8);
    gb::atomic_dec(&n);
    REQUIRE(n.load() == 7);
}

TEST_CASE("atomic: cmpxchg / comp_swap / swap 成功与失败分支", "[unit][atomic]")
{
    std::atomic<int> n{10};

    REQUIRE(gb::atomic_cmpxchg(&n, 10, 20) == 10);
    REQUIRE(n.load() == 20);
    REQUIRE(gb::atomic_cmpxchg(&n, 10, 30) == 20);   // 失败返回实际值
    REQUIRE(n.load() == 20);

    REQUIRE(gb::atomic_comp_swap(&n, 40, 20) == 20);
    REQUIRE(n.load() == 40);
    REQUIRE(gb::atomic_comp_swap(&n, 50, 20) == 40); // 失败不修改
    REQUIRE(n.load() == 40);

    REQUIRE(gb::atomic_swap(&n, 99) == 40);
    REQUIRE(n.load() == 99);
}

TEST_CASE("atomic: 并发递增不丢计数且旧值不重复", "[unit][atomic]")
{
    constexpr int kThreads = 4;
    constexpr int kPerThread = 1000;
    std::atomic<int> n{0};
    std::vector<std::vector<int>> olds(kThreads);
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
    {
        ts.emplace_back([&, t] {
            olds[t].reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i)
                olds[t].push_back(gb::atomic_inc_ret_old(&n));
        });
    }
    for (auto& t : ts) t.join();

    REQUIRE(n.load() == kThreads * kPerThread);
    std::vector<bool> seen(kThreads * kPerThread, false);
    for (const auto& v : olds)
        for (int x : v)
        {
            REQUIRE(x >= 0);
            REQUIRE(x < static_cast<int>(seen.size()));
            REQUIRE_FALSE(seen[x]);
            seen[x] = true;
        }
}
