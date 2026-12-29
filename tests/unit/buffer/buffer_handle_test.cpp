#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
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
#include <cstring>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/unit/buffer/buffer_handle_test.cpp — BufferHandle 联合字段布局
// ============================================================================



TEST_CASE("buffer_handle: WriteBuffer 构造初始化 capacity", "[unit][bufhandle]")
{
    char raw[64]{};
    gb::BufferHandle h(raw, 64);
    REQUIRE(h.data == raw);
    REQUIRE(h.size == 0);
    REQUIRE(h.capacity == 64);
    REQUIRE(h.offset == 64); // union 同一存储
}

TEST_CASE("buffer_handle: ReadBuffer 构造初始化 size/offset", "[unit][bufhandle]")
{
    char raw[32]{};
    std::memcpy(raw, "hello", 5);
    gb::BufferHandle h(raw, 5, 2);
    REQUIRE(h.data == raw);
    REQUIRE(h.size == 5);
    REQUIRE(h.offset == 2);
    REQUIRE(h.capacity == 2); // union 同一存储
    REQUIRE(h.data[h.offset] == 'l');
}

TEST_CASE("buffer_handle: 写入 union 成员会改变另一成员", "[unit][bufhandle]")
{
    char raw[8]{};
    gb::BufferHandle h(raw, 8);
    h.offset = 3;
    REQUIRE(h.capacity == 3);
    h.capacity = 7;
    REQUIRE(h.offset == 7);
}
