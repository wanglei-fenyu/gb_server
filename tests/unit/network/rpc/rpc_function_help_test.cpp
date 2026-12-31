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
    gb::Meta wire{};
    wire.user_unique_id = 7;
    wire.type = 40010;
    const std::string payload = "payload-bytes";
    wb.Append(reinterpret_cast<const char*>(&wire), sizeof(wire));
    wb.Append(payload.data(), static_cast<int>(payload.size()));
    wb.Append("TRAIL", 5);
    wb.SwapOut(rb.get());

    // 真实路径：先由 ReadMeta 消费 30 字节帧头，GetMsgData 从当前读游标取 data_size 字节。
    gb::Meta parsed{};
    REQUIRE(gb::ReadMeta(rb.get(), parsed, sizeof(gb::Meta)));
    std::string out;
    gb::GetMsgData(meta, rb, sizeof(gb::Meta), static_cast<int64_t>(payload.size()), out);
    REQUIRE(out == "payload-bytes");

    // data_size 与剩余字节不符：不足读取失败、多余读取失败，都不能交付半截/越界内容。
    gb::GetMsgData(meta, rb, sizeof(gb::Meta), 100, out);
    REQUIRE(out.empty());
    gb::GetMsgData(meta, rb, sizeof(gb::Meta), 0, out);
    REQUIRE(out.empty());
}

namespace
{
std::string CompressBody(CompressType type, const std::string& input)
{
    gb::WriteBuffer wb;
    std::unique_ptr<gb::AbstractCompressedOutputStream> os(gb::get_compressed_output_stream(&wb, type, 1));
    REQUIRE(os != nullptr);
    size_t offset = 0;
    while (offset < input.size())
    {
        void* data = nullptr;
        int   size = 0;
        REQUIRE(os->Next(&data, &size));
        const size_t take = std::min<size_t>(static_cast<size_t>(size), input.size() - offset);
        std::memcpy(data, input.data() + offset, take);
        if (take < static_cast<size_t>(size))
            os->BackUp(size - static_cast<int>(take));
        offset += take;
    }
    REQUIRE(os->Close());
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb->ToString();
}

gb::ReadBufferPtr MakeFrame(const gb::Meta& meta, const std::string& body)
{
    gb::WriteBuffer wb;
    wb.Append(reinterpret_cast<const char*>(&meta), sizeof(meta));
    if (!body.empty())
        wb.Append(body.data(), static_cast<int>(body.size()));
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb;
}

std::string VarintLenFrame(const std::string& payload)
{
    std::string inner;
    uint32_t len = static_cast<uint32_t>(payload.size());
    do
    {
        uint8_t b = static_cast<uint8_t>(len & 0x7F);
        len >>= 7;
        if (len != 0)
            b |= 0x80;
        inner.push_back(static_cast<char>(b));
    } while (len != 0);
    inner.append(payload);
    return inner;
}
} // namespace

TEST_CASE("rpc_function_help: GetMsgData 压缩载荷完整校验", "[unit][rpc][traits]")
{
    const std::string payload = "compressed-rpc-payload-" + std::string(512, 'z');
    const std::string inner   = VarintLenFrame(payload);

    for (const CompressType type : {CompressTypeLZ4, CompressTypeGzip, CompressTypeZlib})
    {
        gb::Meta meta{};
        meta.compress_type = type;

        // 正常压缩帧
        const std::string comp = CompressBody(type, inner);
        auto rb = MakeFrame(meta, comp);
        gb::Meta parsed{};
        REQUIRE(gb::ReadMeta(rb.get(), parsed, sizeof(gb::Meta)));
        std::string out = "stale";
        REQUIRE(gb::GetMsgData(meta, rb, sizeof(gb::Meta), static_cast<int64_t>(comp.size()), out));
        REQUIRE(out == payload);

        // 截断的压缩数据：必须拒绝，且不能留下部分内容
        if (comp.size() > 4)
        {
            auto truncated = MakeFrame(meta, comp.substr(0, comp.size() - 3));
            REQUIRE(gb::ReadMeta(truncated.get(), parsed, sizeof(gb::Meta)));
            out = "stale";
            REQUIRE_FALSE(gb::GetMsgData(meta, truncated, sizeof(gb::Meta), static_cast<int64_t>(comp.size() - 3), out));
            REQUIRE(out.empty());
        }

        // 内层长度前缀与数据不一致（声明比实际长 / 存在尾随垃圾）：必须拒绝
        std::string bad_inner = inner;
        bad_inner.push_back('X');
        const std::string comp_bad = CompressBody(type, bad_inner);
        auto rb_bad = MakeFrame(meta, comp_bad);
        REQUIRE(gb::ReadMeta(rb_bad.get(), parsed, sizeof(gb::Meta)));
        out = "stale";
        REQUIRE_FALSE(gb::GetMsgData(meta, rb_bad, sizeof(gb::Meta), static_cast<int64_t>(comp_bad.size()), out));
        REQUIRE(out.empty());

        // data_size 与帧内声明不符：读取不足必须拒绝
        auto rb_short = MakeFrame(meta, comp);
        REQUIRE(gb::ReadMeta(rb_short.get(), parsed, sizeof(gb::Meta)));
        out = "stale";
        REQUIRE_FALSE(gb::GetMsgData(meta, rb_short, sizeof(gb::Meta), static_cast<int64_t>(comp.size()) + 1, out));
        REQUIRE(out.empty());
    }
}
