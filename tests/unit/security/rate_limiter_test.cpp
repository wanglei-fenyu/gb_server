#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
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
#include <string>

import gb.base.security;
import gb.test.common;

using gb::security::FixedWindowLimiter;

TEST_CASE("rate_limiter: 固定窗口内放行 limit 次后拒绝", "[unit][security]")
{
    FixedWindowLimiter limiter;
    for (int i = 0; i < 3; ++i)
        REQUIRE(limiter.Allow("k", 1000, 3, 60000));
    REQUIRE_FALSE(limiter.Allow("k", 1000, 3, 60000));
    REQUIRE_FALSE(limiter.Allow("k", 60999, 3, 60000));
}

TEST_CASE("rate_limiter: 窗口滚动后重新计数", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("k", 1000, 2, 1000));
    REQUIRE(limiter.Allow("k", 1500, 2, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 1999, 2, 1000));
    // now - window_start >= window_ms 视为新窗口
    REQUIRE(limiter.Allow("k", 2000, 2, 1000));
    REQUIRE(limiter.Allow("k", 2001, 2, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 2002, 2, 1000));
}

TEST_CASE("rate_limiter: 不同 key 互不影响", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("ip:1.1.1.1", 0, 1, 60000));
    REQUIRE_FALSE(limiter.Allow("ip:1.1.1.1", 0, 1, 60000));
    REQUIRE(limiter.Allow("ip:2.2.2.2", 0, 1, 60000));
    REQUIRE(limiter.Allow("user:alice", 0, 1, 60000));
}

TEST_CASE("rate_limiter: Prune 清理过期窗口", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("a", 0, 5, 1000));
    REQUIRE(limiter.Allow("b", 500, 5, 1000));
    REQUIRE(limiter.Allow("c", 1500, 5, 1000));
    REQUIRE(limiter.Size() == 3);

    limiter.Prune(1500, 1000); // a 过期(>=1000)，b 仍有效(1000<1000? 1500-500=1000 -> 过期)
    REQUIRE(limiter.Size() == 1);
    REQUIRE(limiter.Allow("a", 1500, 5, 1000)); // 清理后重新计数
}

TEST_CASE("rate_limiter: 条目数有界（max_keys 满时拒绝新 key 且不清空已有计数）", "[unit][security]")
{
    FixedWindowLimiter limiter(4);
    // 每个 key 只允许 1 次，填满 4 个槽位
    for (int i = 0; i < 4; ++i)
        REQUIRE(limiter.Allow("k" + std::to_string(i), 0, 1, 1000));
    REQUIRE(limiter.Size() == 4);

    // 未过期时满表：拒绝新 key（而不清空已有条目）
    REQUIRE_FALSE(limiter.Allow("k9", 10, 1, 1000));
    REQUIRE(limiter.Size() == 4);
    // 已有 key 的限流计数未被重置：k0 仍然拒绝
    REQUIRE_FALSE(limiter.Allow("k0", 10, 1, 1000));

    // 窗口过期后：先清理过期条目再接纳新 key，容量保持有界
    REQUIRE(limiter.Allow("k10", 5000, 10, 1000));
    limiter.Prune(5000, 1000);
    REQUIRE(limiter.Size() == 1);
}

TEST_CASE("rate_limiter: 非法参数拒绝且 Reset 清空", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE_FALSE(limiter.Allow("", 0, 1, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 0, 0, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 0, 1, 0));
    REQUIRE(limiter.Size() == 0);

    REQUIRE(limiter.Allow("k", 0, 5, 1000));
    limiter.Reset();
    REQUIRE(limiter.Size() == 0);
}
