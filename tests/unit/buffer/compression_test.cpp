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

namespace
{
std::string CompressToBytes(CompressType type, const std::string& input)
{
    gb::WriteBuffer compressed;
    {
        std::unique_ptr<gb::AbstractCompressedOutputStream> os(
            gb::get_compressed_output_stream(&compressed, type, 1));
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
    }
    auto rb = std::make_shared<gb::ReadBuffer>();
    compressed.SwapOut(rb.get());
    return rb->ToString();
}

gb::ReadBufferPtr BytesToReadBuffer(const std::string& bytes)
{
    gb::WriteBuffer wb;
    if (!bytes.empty())
        wb.Append(bytes.data(), static_cast<int>(bytes.size()));
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb;
}

std::string Lz4Frame(const std::string& compressed_block, bool bad_varint = false)
{
    std::string out;
    uint32_t len = static_cast<uint32_t>(compressed_block.size());
    do
    {
        uint8_t b = static_cast<uint8_t>(len & 0x7F);
        len >>= 7;
        if (len != 0)
            b |= 0x80;
        out.push_back(static_cast<char>(b));
    } while (len != 0);
    if (bad_varint)
    {
        // 未终止的 varint（连续 5 字节高位为 1）应被识别为截断/非法
        out.assign(5, static_cast<char>(0x80));
        return out;
    }
    out.append(compressed_block);
    return out;
} // namespace
} // namespace

TEST_CASE("compression: LZ4 畸形块被拒绝且不发布负长度", "[unit][compress]")
{
    // 1) 压缩块数据损坏：绝不产生“负长度→巨值”的 Next 结果
    const std::string garbage = Lz4Frame(std::string("\xff\xff\xff\xff", 4));
    {
        auto rb = BytesToReadBuffer(garbage);
        std::unique_ptr<gb::AbstractCompressedInputStream> is(
            gb::get_compressed_input_stream(rb.get(), CompressTypeLZ4));
        REQUIRE(is != nullptr);
        const void* data = nullptr;
        int         size = 0;
        REQUIRE_FALSE(is->Next(&data, &size));
        REQUIRE(is->Error() != gb::CompressionError::None);
        REQUIRE_FALSE(is->ExpectAtEnd());
    }

    // 2) 未终止/超长 varint：拒绝
    {
        auto rb = BytesToReadBuffer(Lz4Frame("", true));
        std::unique_ptr<gb::AbstractCompressedInputStream> is(
            gb::get_compressed_input_stream(rb.get(), CompressTypeLZ4));
        REQUIRE(is != nullptr);
        const void* data = nullptr;
        int         size = 0;
        REQUIRE_FALSE(is->Next(&data, &size));
        REQUIRE(is->Error() != gb::CompressionError::None);
    }

    // 3) 声明块长超过单块上限：拒绝（不分配/不读取巨量数据）
    {
        std::string header;
        uint32_t len = 1024 * 1024 * 32;
        do
        {
            uint8_t b = static_cast<uint8_t>(len & 0x7F);
            len >>= 7;
            if (len != 0)
                b |= 0x80;
            header.push_back(static_cast<char>(b));
        } while (len != 0);
        auto rb = BytesToReadBuffer(header);
        std::unique_ptr<gb::AbstractCompressedInputStream> is(
            gb::get_compressed_input_stream(rb.get(), CompressTypeLZ4));
        REQUIRE(is != nullptr);
        const void* data = nullptr;
        int         size = 0;
        REQUIRE_FALSE(is->Next(&data, &size));
        REQUIRE(is->Error() == gb::CompressionError::LimitExceeded);
    }

    // 4) 合法 LZ4 块流 + BackUp/Skip 边界
    const std::string input = PatternBytes(180 * 1024 + 7);
    auto rb = BytesToReadBuffer(CompressToBytes(CompressTypeLZ4, input));
    std::unique_ptr<gb::AbstractCompressedInputStream> is(
        gb::get_compressed_input_stream(rb.get(), CompressTypeLZ4));
    REQUIRE(is != nullptr);
    const void* data = nullptr;
    int         size = 0;
    REQUIRE(is->Next(&data, &size));
    REQUIRE(size > 0);
    const int backup = std::min(size, 16);
    is->BackUp(backup); // 在本次交付范围内回退
    const void* data2 = nullptr;
    int         size2 = 0;
    REQUIRE(is->Next(&data2, &size2));
    REQUIRE(size2 == backup);
    // 回退后重读的内容必须与首次交付的尾部一致（同一块，不跨块回退）
    REQUIRE(std::memcmp(static_cast<const char*>(data) + (size - backup), data2,
                        static_cast<size_t>(backup)) == 0);
    REQUIRE(is->ByteCount() == size);
    // 跨块 Skip 之后仍可正常读到末尾且无错误
    REQUIRE(is->Skip(100));
    while (is->Next(&data, &size)) {}
    REQUIRE(is->Error() == gb::CompressionError::None);
    REQUIRE(is->ExpectAtEnd());
}

TEST_CASE("compression: gzip 截断与损坏被当作错误而非正常 EOF", "[unit][compress]")
{
    const std::string input = PatternBytes(200 * 1024 + 13);
    const std::string gz    = CompressToBytes(CompressTypeGzip, input);

    for (size_t cut : {size_t{1}, size_t{8}, size_t{32}})
    {
        auto rb = BytesToReadBuffer(gz.substr(0, gz.size() - cut));
        std::unique_ptr<gb::AbstractCompressedInputStream> is(
            gb::get_compressed_input_stream(rb.get(), CompressTypeGzip));
        REQUIRE(is != nullptr);
        const void* data = nullptr;
        int         size = 0;
        size_t      total = 0;
        while (is->Next(&data, &size))
            total += static_cast<size_t>(size);
        REQUIRE(total <= input.size());
        REQUIRE(is->Error() != gb::CompressionError::None);
        REQUIRE_FALSE(is->ExpectAtEnd());
    }

    // 损坏数据（翻转中段字节）：CRC/解码错误，拒绝
    std::string broken = gz;
    broken[broken.size() / 2] ^= 0x5A;
    auto rb = BytesToReadBuffer(broken);
    std::unique_ptr<gb::AbstractCompressedInputStream> is(
        gb::get_compressed_input_stream(rb.get(), CompressTypeGzip));
    REQUIRE(is != nullptr);
    const void* data = nullptr;
    int         size = 0;
    while (is->Next(&data, &size)) {}
    REQUIRE(is->Error() != gb::CompressionError::None);
}

TEST_CASE("compression: 拼接多 gzip member 时输出上限累计生效", "[unit][compress]")
{
    const std::string part(64 * 1024, 'A');
    const std::string gz = CompressToBytes(CompressTypeGzip, part);
    // 两个 member 拼接：总解压 128KiB，但上限只允许 64KiB
    auto rb = BytesToReadBuffer(gz + gz);
    constexpr size_t kLimit = 64 * 1024;
    std::unique_ptr<gb::AbstractCompressedInputStream> is(
        gb::get_compressed_input_stream(rb.get(), CompressTypeGzip, kLimit));
    REQUIRE(is != nullptr);
    const void* data = nullptr;
    int         size = 0;
    size_t      total = 0;
    while (is->Next(&data, &size))
        total += static_cast<size_t>(size);
    REQUIRE(total <= kLimit);
    REQUIRE(is->Error() == gb::CompressionError::LimitExceeded);
    REQUIRE_FALSE(is->ExpectAtEnd());
}

TEST_CASE("compression: DecodeCompressedPayload 拒绝截断/损坏并完整返回合法数据", "[unit][compress]")
{
    const std::string input = PatternBytes(100 * 1024 + 5);
    for (const CompressType type : {CompressTypeLZ4, CompressTypeGzip, CompressTypeZlib})
    {
        const std::string comp = CompressToBytes(type, input);
        std::string out;
        REQUIRE(gb::DecodeCompressedPayload(type, comp.data(), comp.size(), gb::kMaxDecompressedBytes, out) ==
                gb::CompressionError::None);
        REQUIRE(out == input);

        out = "stale";
        REQUIRE(gb::DecodeCompressedPayload(type, comp.data(), comp.size() - 1, gb::kMaxDecompressedBytes, out) !=
                gb::CompressionError::None);
        REQUIRE(out.empty());

        out = "stale";
        REQUIRE(gb::DecodeCompressedPayload(type, comp.data(), comp.size(), 1024, out) ==
                gb::CompressionError::LimitExceeded);
        REQUIRE(out.empty());
    }
}
