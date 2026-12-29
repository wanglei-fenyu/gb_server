#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <map>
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
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <string>
#include <cstddef>

import gb.base.misc;
import gb.test.common;

// ============================================================================
// tests/unit/misc/snowflake_test.cpp — 雪花 ID 位域 / 唯一性 / 时钟回拨
// ============================================================================



namespace
{
constexpr uint64_t kBase = gb::Snowflake::kEpochMs + 1'000'000ULL; // 纪元后 1000 秒
}

TEST_CASE("snowflake: 位域布局与 Compose/Decompose 可逆", "[unit][snowflake]")
{
    STATIC_REQUIRE(gb::Snowflake::kEpochMs == 1767225600000ULL); // 2026-01-01T00:00:00Z
    STATIC_REQUIRE(gb::Snowflake::kTimeBits + gb::Snowflake::kTypeBits +
                       gb::Snowflake::kInstanceBits + gb::Snowflake::kSequenceBits ==
                   63);

    const uint64_t id = gb::Snowflake::Compose(kBase + 1234, 1, 1, 7);
    REQUIRE(id != 0);
    REQUIRE((id >> 63) == 0); // 符号位恒 0

    // 手工按位核对：41 位时间(相对纪元) | 5 位类型 | 7 位实例 | 10 位序列
    const uint64_t off = kBase + 1234 - gb::Snowflake::kEpochMs;
    REQUIRE(id == ((off << 22) | (1ULL << 17) | (1ULL << 10) | 7ULL));

    const auto f = gb::Snowflake::Decompose(id);
    REQUIRE(f.time_ms == kBase + 1234);
    REQUIRE(f.app_type == 1);
    REQUIRE(f.instance == 1);
    REQUIRE(f.sequence == 7);

    // 边界：类型 31 / 实例 127 / 序列 1023 / 时间偏移最大值
    const uint64_t max_id = gb::Snowflake::Compose(
        gb::Snowflake::kEpochMs + gb::Snowflake::kMaxTimeOffset, 31, 127, 1023);
    REQUIRE(max_id != 0);
    const auto mf = gb::Snowflake::Decompose(max_id);
    REQUIRE(mf.time_ms == gb::Snowflake::kEpochMs + gb::Snowflake::kMaxTimeOffset);
    REQUIRE(mf.app_type == 31);
    REQUIRE(mf.instance == 127);
    REQUIRE(mf.sequence == 1023);
}

TEST_CASE("snowflake: Compose 非法字段一律返回 0", "[unit][snowflake]")
{
    REQUIRE(gb::Snowflake::Compose(kBase, 0, 1, 0) == 0);        // 类型 0 无效
    REQUIRE(gb::Snowflake::Compose(kBase, 32, 1, 0) == 0);       // 类型越界
    REQUIRE(gb::Snowflake::Compose(kBase, 1, 0, 0) == 0);        // 实例 0 无效
    REQUIRE(gb::Snowflake::Compose(kBase, 1, 128, 0) == 0);      // 实例越界
    REQUIRE(gb::Snowflake::Compose(kBase, 1, 1, 1024) == 0);     // 序列越界
    REQUIRE(gb::Snowflake::Compose(gb::Snowflake::kEpochMs - 1, 1, 1, 0) == 0);
    REQUIRE(gb::Snowflake::Compose(gb::Snowflake::kEpochMs +
                                       gb::Snowflake::kMaxTimeOffset + 1,
                                   1, 1, 0) == 0);

    REQUIRE(gb::Snowflake::Decompose(0).time_ms == 0);
    REQUIRE(gb::Snowflake::Decompose(1ULL << 63).time_ms == 0);
}

TEST_CASE("snowflake: 构造参数校验", "[unit][snowflake]")
{
    gb::Snowflake ok(1, 100); // db 实例 100 合法
    REQUIRE(ok.Valid());
    REQUIRE(ok.AppType() == 1);
    REQUIRE(ok.InstanceId() == 100);
    REQUIRE(ok.NextAt(kBase) != 0);

    gb::Snowflake bad_type(0, 1);
    REQUIRE_FALSE(bad_type.Valid());
    REQUIRE(bad_type.NextAt(kBase) == 0);
    REQUIRE(bad_type.Error().find("app_type") != std::string::npos);

    gb::Snowflake bad_inst(2, 128);
    REQUIRE_FALSE(bad_inst.Valid());
    REQUIRE(bad_inst.NextAt(kBase) == 0);
    REQUIRE(bad_inst.Error().find("instance") != std::string::npos);
}

TEST_CASE("snowflake: 同毫秒递增、溢出顺延下一毫秒", "[unit][snowflake]")
{
    gb::Snowflake gen(2, 3); // game 3 号
    uint64_t prev = gen.NextAt(kBase);
    REQUIRE(prev != 0);
    auto f = gb::Snowflake::Decompose(prev);
    REQUIRE(f.time_ms == kBase);
    REQUIRE(f.app_type == 2);
    REQUIRE(f.instance == 3);
    REQUIRE(f.sequence == 0);

    for (uint32_t expect = 1; expect <= 1023; ++expect)
    {
        const uint64_t id = gen.NextAt(kBase);
        REQUIRE(id > prev);
        f = gb::Snowflake::Decompose(id);
        REQUIRE(f.time_ms == kBase);
        REQUIRE(f.sequence == expect);
        prev = id;
    }

    // 第 1024 个：序列用尽，时间顺延到下一毫秒，序列归 0
    const uint64_t overflow = gen.NextAt(kBase);
    REQUIRE(overflow > prev);
    f = gb::Snowflake::Decompose(overflow);
    REQUIRE(f.time_ms == kBase + 1);
    REQUIRE(f.sequence == 0);

    // 新的一毫秒到来后序列从 0 重新开始
    const uint64_t later = gen.NextAt(kBase + 5);
    f = gb::Snowflake::Decompose(later);
    REQUIRE(f.time_ms == kBase + 5);
    REQUIRE(f.sequence == 0);
    REQUIRE(later > overflow);
}

TEST_CASE("snowflake: 时钟回拨不产生重复或倒退", "[unit][snowflake]")
{
    gb::Snowflake gen(1, 1);
    const uint64_t a = gen.NextAt(kBase + 100);
    const uint64_t b = gen.NextAt(kBase + 50); // 回拨 50ms
    REQUIRE(a != 0);
    REQUIRE(b > a);
    auto f = gb::Snowflake::Decompose(b);
    REQUIRE(f.time_ms == kBase + 100); // 逻辑时钟不倒退
    REQUIRE(f.sequence == 1);

    // 回拨后的同毫秒内继续递增
    const uint64_t c = gen.NextAt(kBase + 50);
    REQUIRE(c > b);
    REQUIRE(gb::Snowflake::Decompose(c).sequence == 2);

    // 真实时间追上来后回到真实毫秒
    const uint64_t d = gen.NextAt(kBase + 1000);
    REQUIRE(d > c);
    REQUIRE(gb::Snowflake::Decompose(d).time_ms == kBase + 1000);
    REQUIRE(gb::Snowflake::Decompose(d).sequence == 0);
}

TEST_CASE("snowflake: 不同服务类型/实例号互不冲突", "[unit][snowflake]")
{
    gb::Snowflake db1(1, 1);
    gb::Snowflake db2(1, 2);
    gb::Snowflake game1(2, 1);
    const uint64_t a = db1.NextAt(kBase);
    const uint64_t b = db2.NextAt(kBase);
    const uint64_t c = game1.NextAt(kBase);
    REQUIRE(a != b);
    REQUIRE(a != c);
    REQUIRE(b != c);
    REQUIRE(gb::Snowflake::Decompose(a).app_type == 1);
    REQUIRE(gb::Snowflake::Decompose(b).instance == 2);
    REQUIRE(gb::Snowflake::Decompose(c).app_type == 2);
}

TEST_CASE("snowflake: 多线程并发生成不重复", "[unit][snowflake]")
{
    gb::Snowflake gen(2, 7);
    constexpr int kThreads = 8;
    constexpr int kPerThread = 5000;
    std::vector<std::vector<uint64_t>> outs(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&gen, &outs, t] {
            outs[t].reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i)
                outs[t].push_back(gen.NextAt(kBase));
        });
    }
    for (auto& th : threads)
        th.join();

    std::set<uint64_t> uniq;
    for (const auto& v : outs)
    {
        for (uint64_t id : v)
        {
            REQUIRE(id != 0);
            uniq.insert(id);
        }
    }
    REQUIRE(uniq.size() == static_cast<size_t>(kThreads * kPerThread));
}
