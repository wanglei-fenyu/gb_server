#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <utility>
#include <functional>
#include <vector>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <array>
#include <mutex>
#include <unordered_set>
#include <coroutine>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <climits>
#include <iostream>
#include <algorithm>
#include <cassert>
#include <shared_mutex>
#include <string.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <asio/ssl.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <deque>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <ikcp.h>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <tuple>
#include <type_traits>
#include <string>
#include <memory>

import gb.runtime.network;
import gb.test.common;

// ============================================================================
// tests/unit/network/rpc/rpc_function_help_test.cpp — 函数特征与载荷提取
// ============================================================================



namespace
{
int FreeFn(int, double) { return 0; }
struct Functor
{
    void operator()(std::string, int) const {}
};
}

TEST_CASE("rpc_function_help: function_traits 提取退化参数", "[unit][rpc][traits]")
{
    using A = gb::function_traits<decltype(&FreeFn)>::args_tuple;
    static_assert(std::is_same_v<A, std::tuple<int, double>>);
    REQUIRE(gb::function_traits<decltype(&FreeFn)>::arity == 2);

    using B = gb::function_traits<Functor>::args_tuple;
    static_assert(std::is_same_v<B, std::tuple<std::string, int>>);
    REQUIRE(gb::function_traits<Functor>::arity == 2);

    auto lambda = [](const int& x, char*) {};
    using C = gb::function_traits<decltype(lambda)>::args_tuple;
    static_assert(std::is_same_v<C, std::tuple<int, char*>>);
    REQUIRE(gb::function_traits<decltype(lambda)>::arity == 2);
}

TEST_CASE("rpc_function_help: tuple_tail_t 跳过前 N 个元素", "[unit][rpc][traits]")
{
    using T = std::tuple<int, double, std::string, char>;
    static_assert(std::is_same_v<gb::tuple_tail_t<0, T>, T>);
    static_assert(std::is_same_v<gb::tuple_tail_t<1, T>, std::tuple<double, std::string, char>>);
    static_assert(std::is_same_v<gb::tuple_tail_t<2, T>, std::tuple<std::string, char>>);
    static_assert(std::is_same_v<gb::tuple_tail_t<4, T>, std::tuple<>>);
    REQUIRE(std::tuple_size_v<gb::tuple_tail_t<3, T>> == 1);
}

TEST_CASE("rpc_function_help: GetMsgData 未压缩按 meta_size/data_size 切片", "[unit][rpc][traits]")
{
    gb::Meta meta{};
    meta.compress_type = CompressTypeNone;

    auto rb = std::make_shared<gb::ReadBuffer>();
    gb::WriteBuffer wb;
    const std::string frame = "META" + std::string("payload-bytes") + "TRAIL";
    wb.Append(frame.data(), static_cast<int>(frame.size()));
    wb.SwapOut(rb.get());

    std::string out;
    gb::GetMsgData(meta, rb, 4, 13, out);
    REQUIRE(out == "payload-bytes");

    gb::GetMsgData(meta, rb, 0, 4, out);
    REQUIRE(out == "META");
    gb::GetMsgData(meta, rb, 0, 0, out);
    REQUIRE(out.empty());
}
