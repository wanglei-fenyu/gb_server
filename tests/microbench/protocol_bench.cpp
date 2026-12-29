#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <vector>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstring>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <optional>
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <climits>
#include <iostream>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <ikcp.h>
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
#include <cstdint>

import gb.base.buffer;
import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/microbench/protocol_bench.cpp — 协议层微基准
// ============================================================================



using namespace testutil;

TEST_CASE("microbench: 协议头校验与 ReadMeta", "[microbench][protocol]")
{
    PrintBenchTitle("protocol: ValidateMessageHeader / ReadMeta");

    const auto header = ValidHeader(sizeof(gb::Meta), 128);
    volatile bool sink_bool = false;
    Measure("ValidateMessageHeader (valid)", 0, 2000, 1000000, [&]() {
        sink_bool = gb::ValidateMessageHeader(header);
    });
    (void)sink_bool;

    const auto bad_header = MakeHeader(sizeof(gb::Meta), 10, 9999);
    Measure("ValidateMessageHeader (invalid)", 0, 2000, 1000000, [&]() {
        sink_bool = gb::ValidateMessageHeader(bad_header);
    });

    // ReadMeta：每轮新建 ReadBuffer（含 TranBufPool 分配），代表完整收包开销
    const gb::Meta meta{};
    const std::string meta_bytes = MakeMetaBytes(meta);
    const std::string payload = std::string(128, 'p');
    Measure("ReadMeta (new ReadBuffer + 30B meta)", 30, 2000, 200000, [&]() {
        gb::WriteBuffer wb;
        wb.Append(meta_bytes.data(), static_cast<int>(meta_bytes.size()));
        wb.Append(payload.data(), static_cast<int>(payload.size()));
        auto rb = std::make_shared<gb::ReadBuffer>();
        wb.SwapOut(rb.get());
        gb::Meta out{};
        sink_bool = gb::ReadMeta(rb.get(), out, sizeof(gb::Meta));
    });

    // 仅 BackUp 路径：直接把 payload 放在一块里反复读
    const int64_t size = static_cast<int64_t>(meta_bytes.size() + payload.size());
    Measure("MessageHeader size arithmetic (per frame)", 0, 10000, 1000000, [&]() {
        volatile int64_t m = header.meta_size;
        volatile int64_t d = header.data_size;
        volatile int64_t total = m + d;
        g_bench_sink = static_cast<uint64_t>(total);
    });

    SUCCEED("protocol microbench done");
}
