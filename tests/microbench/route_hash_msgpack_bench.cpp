#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string_view>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <cassert>
#include <memory>
#include <thread>
#include <functional>
#include <shared_mutex>
#include <asio.hpp>
#include <filesystem>
#include <fstream>
#include <climits>
#include <iostream>
#include <spdlog/spdlog.h>
#include <source_location>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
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
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <string>
#include <vector>
#include <cstring>
#include <cstdint>
#include <cstddef>

import gb.base.misc;
import gb.base.msgpack;
import gb.runtime.router;
import gb.test.common;

// ============================================================================
// tests/microbench/route_hash_msgpack_bench.cpp — 路由 / 哈希 / msgpack 微基准
// ============================================================================



using namespace testutil;

TEST_CASE("microbench: 路由表 Lookup", "[microbench][route]")
{
    PrintBenchTitle("route: LockFreeRouteTable::Lookup");

    for (int entries : {100, 10000})
    {
        gb::LockFreeRouteTable table;
        for (int i = 0; i < entries; ++i)
            table.Bind(static_cast<uint64_t>(i) * 100, static_cast<uint64_t>(i) * 100 + 100,
                       static_cast<uint32_t>(i % 8));
        table.Freeze();

        const uint32_t span = static_cast<uint32_t>(entries) * 100;
        uint32_t rng = 0x12345;
        Measure(entries == 100 ? "Lookup (100 entries)" : "Lookup (10000 entries)",
                sizeof(gb::LockFreeRouteTable::Entry), 10000, 1000000, [&]() {
                    rng = rng * 1664525u + 1013904223u;
                    g_bench_sink += table.Lookup(rng % span);
                });
    }
    SUCCEED("route microbench done");
}

TEST_CASE("microbench: MD5 哈希吞吐", "[microbench][hash]")
{
    PrintBenchTitle("hash: MD5");

    // 使用不含 '\0' 的可打印数据，确保 MD5Hash64 的 strlen 计算得到完整长度
    for (size_t len : {size_t(16), size_t(1024), size_t(64 * 1024)})
    {
        const std::string data = PatternBytes(len);
        const std::string label = "MD5Hash64 " + std::to_string(len) + "B";
        Measure(label.c_str(), static_cast<int64_t>(len), 100, len > 4096 ? 2000 : 100000, [&]() {
            g_bench_sink += gb::md5::MD5Hash64(data.c_str());
        });
    }
    SUCCEED("hash microbench done");
}

TEST_CASE("microbench: msgpack 编解码", "[microbench][msgpack]")
{
    PrintBenchTitle("msgpack: pack / unpack");

    std::map<std::string, int64_t> obj;
    for (int i = 0; i < 10; ++i)
        obj["key_" + std::to_string(i)] = i * 100;

    std::vector<uint8_t> packed;
    Measure("pack map(10 entries)", 0, 1000, 100000, [&]() {
        packed = gb::msgpack::pack(obj);
        g_bench_sink += packed.size();
    });

    REQUIRE(!packed.empty());
    auto check = gb::msgpack::pack(obj);
    REQUIRE(check == packed);

    Measure("unpack map(10 entries)", static_cast<int64_t>(packed.size()), 1000, 100000, [&]() {
        auto [out] = gb::msgpack::unpack<std::map<std::string, int64_t>>(packed);
        g_bench_sink += out.size();
    });

    const std::string big_str = RandomBytes(4096, 9);
    std::vector<uint8_t> packed_str;
    Measure("pack string 4KB", 4096, 500, 50000, [&]() {
        packed_str = gb::msgpack::pack(big_str);
        g_bench_sink += packed_str.size();
    });
    Measure("unpack string 4KB", 4096, 500, 50000, [&]() {
        auto [out] = gb::msgpack::unpack<std::string>(packed_str);
        g_bench_sink += out.size();
    });

    SUCCEED("msgpack microbench done");
}
