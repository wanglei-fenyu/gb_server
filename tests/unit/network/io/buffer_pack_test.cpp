#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>
#include <climits>
#include <iostream>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <sol/sol.hpp>
#include <math.h>
#include <array>
#include <list>
#include <set>
#include <system_error>
#include <unordered_set>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include "common/common.pb.h"
#include <string>
#include <tuple>
#include <type_traits>
#include <memory>
#include <cstdint>

import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/unit/network/io/buffer_pack_test.cpp — PackBuffer 各分支
// ============================================================================



TEST_CASE("buffer_pack: 单参数 msgpack 编码可解回", "[unit][bufferpack]")
{
    std::string s = "hello";
    auto rb = gb::PackBuffer(s);
    REQUIRE(rb != nullptr);
    const std::string bytes = rb->ToString();
    REQUIRE_FALSE(bytes.empty());
    auto [back] = gb::msgpack::unpack<std::string>(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    REQUIRE(back == "hello");
    REQUIRE(s == "hello"); // 左值实参不能被意外移动

    int n = 42;
    auto rb2 = gb::PackBuffer(n);
    const std::string bytes2 = rb2->ToString();
    auto [n2] = gb::msgpack::unpack<int>(reinterpret_cast<const uint8_t*>(bytes2.data()), bytes2.size());
    REQUIRE(n2 == 42);
}

TEST_CASE("buffer_pack: 多参数打包为 tuple", "[unit][bufferpack]")
{
    auto rb = gb::PackBuffer(std::string("a"), 7, true);
    REQUIRE(rb != nullptr);
    const std::string bytes = rb->ToString();
    REQUIRE_FALSE(bytes.empty());
    auto [s, n, b] = gb::msgpack::unpack<std::string, int, bool>(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    REQUIRE(s == "a");
    REQUIRE(n == 7);
    REQUIRE(b == true);
}

TEST_CASE("buffer_pack: ReadBufferPtr 直接透传", "[unit][bufferpack]")
{
    auto rb = std::make_shared<gb::ReadBuffer>();
    gb::WriteBuffer wb;
    const std::string raw = "already-packed";
    wb.Append(raw.data(), static_cast<int>(raw.size()));
    wb.SwapOut(rb.get());

    auto out = gb::PackBuffer(rb);
    REQUIRE(out.get() == rb.get());
    REQUIRE(rb != nullptr); // 透传不应掏空原 shared_ptr
    REQUIRE(out->ToString() == raw);
}

TEST_CASE("buffer_pack: protobuf Message 序列化分支", "[unit][bufferpack]")
{
    // 生成的消息类型见 cpp_services/protobuf/msg.pb.h；用最小可用消息覆盖 Message 分支
    TestMsg msg;
    msg.set_msg("packed");
    msg.set_index(123);
    auto rb = gb::PackBuffer(msg);
    REQUIRE(rb != nullptr);
    const std::string bytes = rb->ToString();
    REQUIRE_FALSE(bytes.empty());

    TestMsg decoded;
    REQUIRE(decoded.ParseFromString(bytes));
    REQUIRE(decoded.msg() == "packed");
    REQUIRE(decoded.index() == 123);

    REQUIRE(bytes == rb->ToString());
}

// PackBuffer 的转发引用重载对指针左值曾因 remove_pointer_t 作用于引用类型而误判，
// 这里同时固定类型萃取契约与运行时序列化结果。
TEST_CASE("buffer_pack: protobuf Message 指针序列化分支", "[unit][bufferpack]")
{
    TestMsg msg;
    msg.set_msg("pointer");
    msg.set_index(9);
    TestMsg* ptr = &msg;

    using Tuple = std::tuple<TestMsg*&>;
    using Elem = std::tuple_element_t<0, Tuple>;
    using Bare = std::decay_t<std::remove_pointer_t<std::decay_t<Elem>>>;
    static_assert(std::is_base_of_v<google::protobuf::Message, Bare>);
    static_assert(std::is_pointer_v<std::decay_t<Elem>>);

    auto rb = gb::PackBuffer(ptr);
    REQUIRE(rb != nullptr);
    const std::string bytes = rb->ToString();
    REQUIRE_FALSE(bytes.empty());
    TestMsg decoded;
    REQUIRE(decoded.ParseFromString(bytes));
    REQUIRE(decoded.msg() == "pointer");
    REQUIRE(decoded.index() == 9);
}
