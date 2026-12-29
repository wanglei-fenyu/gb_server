#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string_view>
#include <thread>
#include <climits>
#include <map>
#include <iostream>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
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
#include <vector>
#include <cstddef>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/unit/buffer/lz4_raw_test.cpp — 原始 LZ4 API 边界与往返
// ============================================================================



namespace
{
using namespace testutil;

std::string RoundTrip(const std::string& input)
{
    const int bound = gb::LZ4_compressBound(static_cast<int>(input.size()));
    std::string compressed(static_cast<size_t>(bound), '\0');
    const int n = gb::LZ4_compress(input.data(), compressed.data(), static_cast<int>(input.size()));
    REQUIRE(n > 0);
    REQUIRE(n <= bound);
    compressed.resize(static_cast<size_t>(n));

    std::string out(input.size(), '\0');
    const int read = gb::LZ4_uncompress(compressed.data(), out.data(), static_cast<int>(out.size()));
    REQUIRE(read == n);
    return out;
}
}

TEST_CASE("lz4 raw: compressBound 单调且覆盖最坏情况", "[unit][lz4raw]")
{
    REQUIRE(gb::LZ4_compressBound(0) == 16);
    int prev = gb::LZ4_compressBound(0);
    for (int n : {1, 10, 255, 256, 1024, 65536, 1 << 20})
    {
        const int b = gb::LZ4_compressBound(n);
        REQUIRE(b >= n);
        REQUIRE(b >= prev);
        prev = b;
    }
}

TEST_CASE("lz4 raw: 压缩解压往返各类数据", "[unit][lz4raw]")
{
    REQUIRE(RoundTrip("a") == "a");
    REQUIRE(RoundTrip("hello world") == "hello world");
    REQUIRE(RoundTrip(PatternBytes(4096)) == PatternBytes(4096));
    REQUIRE(RoundTrip(std::string(70000, 'x')) == std::string(70000, 'x')); // 跨 64KB ctx 分支
    REQUIRE(RoundTrip(RandomBytes(4096, 0xDEADBEEFu)) == RandomBytes(4096, 0xDEADBEEFu));
}

TEST_CASE("lz4 raw: unknownOutputSize 与显式 ctx 版本一致", "[unit][lz4raw]")
{
    const std::string input = PatternBytes(2048);
    const int bound = gb::LZ4_compressBound(static_cast<int>(input.size()));
    std::string compressed(static_cast<size_t>(bound), '\0');

    const int n = gb::LZ4_compress(input.data(), compressed.data(), static_cast<int>(input.size()));
    REQUIRE(n > 0);

    std::string out(input.size(), '\0');
    const int decoded = gb::LZ4_uncompress_unknownOutputSize(
        compressed.data(), out.data(), n, static_cast<int>(out.size()));
    REQUIRE(decoded == static_cast<int>(input.size()));
    REQUIRE(out == input);

    // 显式 ctx 版本（<64KB 走 64k ctx）
    void* ctx = nullptr;
    std::string compressed2(static_cast<size_t>(bound), '\0');
    const int n2 = gb::LZ4_compress64kCtx(&ctx, input.data(), compressed2.data(),
                                          static_cast<int>(input.size()));
    REQUIRE(n2 > 0);
    std::string out2(input.size(), '\0');
    REQUIRE(gb::LZ4_uncompress(compressed2.data(), out2.data(),
                               static_cast<int>(out2.size())) == n2);
    REQUIRE(out2 == input);
}

TEST_CASE("lz4 raw: 截断/损坏的压缩流返回负值", "[unit][lz4raw]")
{
    const std::string input = PatternBytes(1024);
    const int bound = gb::LZ4_compressBound(static_cast<int>(input.size()));
    std::string compressed(static_cast<size_t>(bound), '\0');
    const int n = gb::LZ4_compress(input.data(), compressed.data(), static_cast<int>(input.size()));
    REQUIRE(n > 4);

    std::string out(input.size(), '\0');
    // 只给一半输入，且 maxOutputSize 受控，不应越界写或崩溃
    const int r = gb::LZ4_uncompress_unknownOutputSize(
        compressed.data(), out.data(), n / 2, static_cast<int>(out.size()));
    REQUIRE(r <= 0);
}
