#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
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
#include <cstdint>
#include <cstddef>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/microbench/buffer_bench.cpp — 缓冲与压缩微基准
// ============================================================================



using namespace testutil;

namespace
{

gb::ReadBufferPtr ToRB(gb::WriteBuffer& wb)
{
    auto rb = std::make_shared<gb::ReadBuffer>();
    wb.SwapOut(rb.get());
    return rb;
}

} // namespace

TEST_CASE("microbench: WriteBuffer 写入吞吐", "[microbench][buffer]")
{
    PrintBenchTitle("buffer: WriteBuffer / ReadBuffer");

    const std::string small = RandomBytes(64, 1);
    Measure("WriteBuffer append 64B (new buffer)", small.size(), 2000, 200000, [&]() {
        gb::WriteBuffer wb;
        wb.Append(small.data(), static_cast<int>(small.size()));
        g_bench_sink += static_cast<uint64_t>(wb.ByteCount());
    });

    const std::string med = RandomBytes(4096, 2);
    Measure("WriteBuffer append 4KB (new buffer)", med.size(), 1000, 50000, [&]() {
        gb::WriteBuffer wb;
        wb.Append(med.data(), static_cast<int>(med.size()));
        g_bench_sink += static_cast<uint64_t>(wb.ByteCount());
    });

    const std::string big = RandomBytes(1024 * 1024, 3);
    Measure("WriteBuffer append 1MB (new buffer)", big.size(), 20, 200, [&]() {
        gb::WriteBuffer wb;
        wb.Append(big.data(), static_cast<int>(big.size()));
        g_bench_sink += static_cast<uint64_t>(wb.ByteCount());
    });

    // 写一次，重复遍历读取（避免分配主导）
    gb::WriteBuffer wb;
    wb.Append(big.data(), static_cast<int>(big.size()));
    auto rb = ToRB(wb);
    const std::string parsed = rb->ToString();
    REQUIRE(parsed.size() == big.size());

    Measure("ReadBuffer ToString 1MB", big.size(), 20, 200, [&]() {
        g_bench_sink += rb->ToString().size();
    });

    // 复用 ReadBuffer（每次共享块引用），遍历 Next 读取
    Measure("ReadBuffer Next 1MB (shared block refs)", big.size(), 20, 200, [&]() {
        auto view = std::make_shared<gb::ReadBuffer>();
        view->Append(rb.get());
        const void* data = nullptr;
        int size = 0;
        size_t total = 0;
        while (view->Next(&data, &size))
            total += static_cast<size_t>(size);
        g_bench_sink += total;
    });

    SUCCEED("buffer microbench done");
}

TEST_CASE("microbench: LZ4 / Gzip 压缩吞吐", "[microbench][compress]")
{
    PrintBenchTitle("compression: LZ4 / Gzip");

    const std::string pattern = PatternBytes(64 * 1024);
    const std::string random  = RandomBytes(64 * 1024, 7);

    auto runCompress = [](const char* name, const std::string& input, CompressType type) {
        gb::WriteBuffer out;
        auto os = std::unique_ptr<gb::AbstractCompressedOutputStream>(
            gb::get_compressed_output_stream(&out, type, 1));
        REQUIRE(os != nullptr);

        Measure(name, input.size(), 20, 1000, [&]() {
            gb::WriteBuffer w;
            auto stream = std::unique_ptr<gb::AbstractCompressedOutputStream>(
                gb::get_compressed_output_stream(&w, type, 1));
            size_t off = 0;
            while (off < input.size())
            {
                void* data = nullptr;
                int size = 0;
                stream->Next(&data, &size);
                const size_t take = std::min<size_t>(size, input.size() - off);
                std::memcpy(data, input.data() + off, take);
                if (take < static_cast<size_t>(size))
                    stream->BackUp(size - static_cast<int>(take));
                off += take;
            }
            stream->Close();
            g_bench_sink += static_cast<uint64_t>(w.ByteCount());
        });
    };

    runCompress("LZ4 compress 64KB pattern", pattern, CompressTypeLZ4);
    runCompress("LZ4 compress 64KB random", random, CompressTypeLZ4);
    runCompress("Gzip compress 64KB pattern", pattern, CompressTypeGzip);
    runCompress("Gzip compress 64KB random", random, CompressTypeGzip);

    // 解压基准：先压缩一次得到 ReadBuffer 数据，再反复构造解压流
    for (CompressType type : {CompressTypeLZ4, CompressTypeGzip})
    {
        gb::WriteBuffer compressed;
        {
            auto os = std::unique_ptr<gb::AbstractCompressedOutputStream>(
                gb::get_compressed_output_stream(&compressed, type, 1));
            size_t off = 0;
            while (off < pattern.size())
            {
                void* data = nullptr;
                int size = 0;
                os->Next(&data, &size);
                const size_t take = std::min<size_t>(size, pattern.size() - off);
                std::memcpy(data, pattern.data() + off, take);
                if (take < static_cast<size_t>(size))
                    os->BackUp(size - static_cast<int>(take));
                off += take;
            }
            os->Close();
        }
        auto rb = ToRB(compressed);

        const char* title = (type == CompressTypeLZ4) ? "LZ4 decompress 64KB pattern"
                                                       : "Gzip decompress 64KB pattern";
        Measure(title, pattern.size(), 20, 1000, [&]() {
            auto is = std::unique_ptr<gb::AbstractCompressedInputStream>(
                gb::get_compressed_input_stream(rb.get(), type));
            const void* data = nullptr;
            int size = 0;
            size_t total = 0;
            while (is->Next(&data, &size))
                total += static_cast<size_t>(size);
            g_bench_sink += total;
        });
    }

    SUCCEED("compression microbench done");
}
