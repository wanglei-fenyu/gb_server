#include <algorithm>
#include <cassert>
#include <memory>
#include <array>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <asio.hpp>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <climits>
#include <iostream>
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
#include <lua.hpp>
#include <sol/sol.hpp>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <thread>
#include <vector>
#include <cstdint>

import gb.runtime.router;
import gb.test.common;

// ============================================================================
// tests/unit/network/route_table_test.cpp — LockFreeRouteTable 功能与并发快照测试
// ============================================================================



using namespace testutil;

TEST_CASE("route: 空表查找返回无效 Worker", "[unit][route]")
{
    gb::LockFreeRouteTable table;
    REQUIRE(table.IsEmpty());
    REQUIRE(table.Lookup(0) == gb::LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(12345) == gb::LockFreeRouteTable::kInvalidWorker);

    table.Freeze();
    REQUIRE(table.IsEmpty());
    REQUIRE(table.Lookup(999) == gb::LockFreeRouteTable::kInvalidWorker);
}

TEST_CASE("route: Bind / Freeze / Lookup / Unbind 基本语义", "[unit][route]")
{
    gb::LockFreeRouteTable table;

    // 绑定区间 [100, 200) → worker 1；单例 500 → worker 2
    table.Bind(100, 200, 1);
    table.BindSingle(500, 2);
    table.Freeze();

    REQUIRE_FALSE(table.IsEmpty());
    REQUIRE(table.Lookup(99) == gb::LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(100) == 1);
    REQUIRE(table.Lookup(150) == 1);
    REQUIRE(table.Lookup(199) == 1);
    REQUIRE(table.Lookup(200) == gb::LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(500) == 2);
    REQUIRE(table.Lookup(501) == gb::LockFreeRouteTable::kInvalidWorker);

    // 解除单例
    table.Unbind(500);
    table.Freeze();
    REQUIRE(table.Lookup(500) == gb::LockFreeRouteTable::kInvalidWorker);

    // 解除区间中间的值会拆分为两段
    table.Unbind(150);
    table.Freeze();
    REQUIRE(table.Lookup(149) == 1);
    REQUIRE(table.Lookup(150) == gb::LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(151) == 1);

    // 解除区间端点
    table.Unbind(100);
    table.Freeze();
    REQUIRE(table.Lookup(100) == gb::LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(101) == 1);
}

TEST_CASE("route: 重叠绑定覆盖旧区间（含完全包围拆分）", "[unit][route]")
{
    gb::LockFreeRouteTable table;
    table.Bind(10, 100, 1);
    table.Freeze();
    REQUIRE(table.Lookup(50) == 1);

    // 在中间覆盖 [30, 40) → worker 2，旧区间应拆成两段
    table.Bind(30, 40, 2);
    table.Freeze();
    REQUIRE(table.Lookup(29) == 1);
    REQUIRE(table.Lookup(30) == 2);
    REQUIRE(table.Lookup(39) == 2);
    REQUIRE(table.Lookup(40) == 1);
    REQUIRE(table.Lookup(99) == 1);

    // 完全包含旧区间的绑定覆盖全部
    table.Bind(0, 1000, 3);
    table.Freeze();
    REQUIRE(table.Lookup(0) == 3);
    REQUIRE(table.Lookup(39) == 3);
    REQUIRE(table.Lookup(999) == 3);
    REQUIRE(table.Lookup(1000) == gb::LockFreeRouteTable::kInvalidWorker);

    // 反向：用小区间覆盖大区间不应影响区间外
    table.Bind(500, 600, 4);
    table.Freeze();
    REQUIRE(table.Lookup(499) == 3);
    REQUIRE(table.Lookup(500) == 4);
    REQUIRE(table.Lookup(599) == 4);
    REQUIRE(table.Lookup(600) == 3);
}

TEST_CASE("route: 未 Freeze 的修改对读端不可见", "[unit][route]")
{
    gb::LockFreeRouteTable table;
    table.Bind(1, 10, 1);
    table.Freeze();
    REQUIRE(table.Lookup(5) == 1);

    table.Bind(1, 10, 2); // 仅写入 pending，不发快照
    REQUIRE(table.Lookup(5) == 1);

    table.Freeze();
    REQUIRE(table.Lookup(5) == 2);
}

TEST_CASE("route: 高并发读写快照不崩溃且结果合法", "[unit][route]")
{
    gb::LockFreeRouteTable table;
    table.Bind(0, 1024, 1);
    table.Freeze();

    std::atomic<bool> stop{false};
    std::atomic<int>  bad_results{0};
    std::atomic<int64_t> lookups{0};

    // 4 个读线程持续查找；主线程改写并 Freeze 数百轮
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r)
    {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed))
            {
                for (uint64_t id = 0; id < 2048; ++id)
                {
                    const uint32_t w = table.Lookup(id);
                    // 任何时刻快照中的 worker 只能是 1~4 或无效
                    if (w != gb::LockFreeRouteTable::kInvalidWorker && (w < 1 || w > 4))
                        bad_results.fetch_add(1, std::memory_order_relaxed);
                    lookups.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int round = 0; round < 200; ++round)
    {
        const uint32_t worker = static_cast<uint32_t>((round % 4) + 1);
        table.Bind(0, 1024, worker);
        table.Freeze();
        table.Unbind(512);
        table.Freeze();
        table.BindSingle(512, worker);
        table.Freeze();
    }

    stop.store(true);
    for (auto& t : readers)
        t.join();

    REQUIRE(bad_results.load() == 0);
    REQUIRE(lookups.load() > 0);
    const uint32_t w = table.Lookup(511);
    REQUIRE((w >= 1 && w <= 4));
}
