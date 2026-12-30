#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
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
#include <memory>
#include <string>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cstddef>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/unit/buffer/compression_test.cpp — LZ4 / Gzip / Zlib 压缩往返与边界
// ============================================================================



using namespace testutil;

namespace
{

std::string CompressAll(CompressType type, const std::string& input, int level = 1)
{
    gb::WriteBuffer compressed;
    {
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&compressed, type, level));
        REQUIRE(os != nullptr);

        size_t offset = 0;
        while (offset < input.size())
        {
            void* data = nullptr;
            int size = 0;
            REQUIRE(os->Next(&data, &size));
            const size_t take = std::min<size_t>(static_cast<size_t>(size), input.size() - offset);
            std::memcpy(data, input.data() + offset, take);
            if (take < static_cast<size_t>(size))
                os->BackUp(size - static_cast<int>(take));
            offset += take;
        }
        REQUIRE(os->Close());
    }

    auto rb = std::make_shared<gb::ReadBuffer>();
    compressed.SwapOut(rb.get());

    std::unique_ptr<gb::AbstractCompressedInputStream> is(
        gb::get_compressed_input_stream(rb.get(), type));
    REQUIRE(is != nullptr);

    std::string output;
    const void* data = nullptr;
    int size = 0;
    while (is->Next(&data, &size))
    {
        if (size > 0)
            output.append(static_cast<const char*>(data), size);
    }
    return output;
}

} // namespace

TEST_CASE("compression: 各算法小数据往返一致", "[unit][compress]")
{
    const std::string input = "hello compression world! hello compression world!";

    REQUIRE(CompressAll(CompressTypeLZ4, input) == input);
    REQUIRE(CompressAll(CompressTypeGzip, input) == input);
    REQUIRE(CompressAll(CompressTypeZlib, input) == input);
}

TEST_CASE("compression: 空数据与单字节数据", "[unit][compress]")
{
    REQUIRE(CompressAll(CompressTypeLZ4, "") == "");
    REQUIRE(CompressAll(CompressTypeGzip, "") == "");
    REQUIRE(CompressAll(CompressTypeZlib, "") == "");

    REQUIRE(CompressAll(CompressTypeLZ4, "x") == "x");
    REQUIRE(CompressAll(CompressTypeGzip, "x") == "x");
    REQUIRE(CompressAll(CompressTypeZlib, "x") == "x");
}

TEST_CASE("compression: 多块大数据（>1MB）往返一致", "[unit][compress]")
{
    const std::string pattern = PatternBytes(256 * 1024 + 37); // 可压缩、跨多个块
    const std::string random  = RandomBytes(512 * 1024 + 11, 0xABCDEF); // 不可压缩

    REQUIRE(CompressAll(CompressTypeLZ4, pattern) == pattern);
    REQUIRE(CompressAll(CompressTypeLZ4, random) == random);
    REQUIRE(CompressAll(CompressTypeGzip, pattern) == pattern);
    REQUIRE(CompressAll(CompressTypeGzip, random) == random);
    REQUIRE(CompressAll(CompressTypeZlib, pattern) == pattern);
    REQUIRE(CompressAll(CompressTypeZlib, random) == random);
}

TEST_CASE("compression: 未知压缩类型返回空指针", "[unit][compress]")
{
    gb::WriteBuffer wb;
    auto rb = std::make_shared<gb::ReadBuffer>();

    REQUIRE(gb::get_compressed_output_stream(&wb, static_cast<CompressType>(99), 1) == nullptr);
    REQUIRE(gb::get_compressed_input_stream(rb.get(), static_cast<CompressType>(99)) == nullptr);
}

TEST_CASE("compression: 解压输出超过上限时强制截断（解压炸弹防护）", "[unit][compress]")
{
    const std::string huge(4 * 1024 * 1024, 'A'); // 4MiB 高可压缩数据
    gb::WriteBuffer compressed;
    {
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&compressed, CompressTypeGzip, 1));
        REQUIRE(os != nullptr);
        size_t offset = 0;
        while (offset < huge.size())
        {
            void* data = nullptr;
            int   size = 0;
            REQUIRE(os->Next(&data, &size));
            const size_t take = std::min<size_t>(static_cast<size_t>(size), huge.size() - offset);
            std::memcpy(data, huge.data() + offset, take);
            if (take < static_cast<size_t>(size))
                os->BackUp(size - static_cast<int>(take));
            offset += take;
        }
        REQUIRE(os->Close());
    }
    auto rb = std::make_shared<gb::ReadBuffer>();
    compressed.SwapOut(rb.get());

    constexpr size_t kLimit = 64 * 1024;
    std::unique_ptr<gb::AbstractCompressedInputStream> is(
        gb::get_compressed_input_stream(rb.get(), CompressTypeGzip, kLimit));
    REQUIRE(is != nullptr);
    std::string output;
    const void* data = nullptr;
    int size = 0;
    while (is->Next(&data, &size))
    {
        if (size > 0)
        {
            output.append(static_cast<const char*>(data), size);
            if (output.size() > kLimit * 2)
                break; // 超限后流应很快返回 false
        }
    }
    CHECK(output.size() < huge.size());
    CHECK(output.size() <= kLimit * 2);
}
