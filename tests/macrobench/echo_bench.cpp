#include <asio.hpp>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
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
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <cstddef>

import gb.test.common;

// ============================================================================
// tests/macrobench/echo_bench.cpp — 宏基准：真实 TCP 回环延迟 / 吞吐 / 并发
//
// 使用 LoopbackServer（真实 Server/Listener/Session + 回显）与同步 RawTcpClient，
// 覆盖：单连接 ping-pong 延迟分布、流水线吞吐、帧大小扫描、多连接并发。
// ============================================================================


using namespace testutil;

namespace
{

std::string MakeEchoPayload(size_t size, char fill)
{
    return std::string(size, fill);
}

std::string MakeEchoFrame(const std::string& payload)
{
    gb::Meta meta{};
    meta.mode = gb::MsgMode::Msg;
    meta.type = 1001;
    return BuildFrame(&meta, payload);
}

struct FrameRecv
{
    bool        ok{false};
    std::string payload;
};

FrameRecv RecvFrame(RawTcpClient& client)
{
    FrameRecv result;
    std::string hdr;
    if (!client.RecvExact(hdr, sizeof(gb::MessageHeader)))
        return result;

    gb::MessageHeader h{};
    std::memcpy(&h, hdr.data(), sizeof(h));
    if (h.meta_size < 0 || h.data_size < 0 || h.meta_size > 1024
        || h.data_size > 16 * 1024 * 1024)
    {
        return result;
    }

    std::string body;
    const size_t total = static_cast<size_t>(h.meta_size) + static_cast<size_t>(h.data_size);
    if (!client.RecvExact(body, total))
        return result;

    result.ok      = true;
    result.payload = body.substr(static_cast<size_t>(h.meta_size),
                                 static_cast<size_t>(h.data_size));
    return result;
}

void RunPingPong(const char* label, uint16_t port, size_t payload_size, int iterations)
{
    RawTcpClient client;
    REQUIRE(client.Connect(port));

    const std::string payload = MakeEchoPayload(payload_size, 'p');
    const std::string frame   = MakeEchoFrame(payload);

    // 预热
    for (int i = 0; i < 10; ++i)
    {
        REQUIRE(client.SendAll(frame));
        FrameRecv r = RecvFrame(client);
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
    }

    std::vector<double> rtt_us;
    rtt_us.reserve(iterations);

    const auto total_start = Clock::now();
    for (int i = 0; i < iterations; ++i)
    {
        const auto t0 = Clock::now();
        REQUIRE(client.SendAll(frame));
        FrameRecv r = RecvFrame(client);
        REQUIRE(r.ok);
        REQUIRE(r.payload == payload);
        const auto t1 = Clock::now();
        rtt_us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
    }
    const auto total_ms = ElapsedMs(total_start);

    std::sort(rtt_us.begin(), rtt_us.end());
    const double p50 = rtt_us[rtt_us.size() * 50 / 100];
    const double p95 = rtt_us[rtt_us.size() * 95 / 100];
    const double p99 = rtt_us[rtt_us.size() * 99 / 100];
    const double avg = rtt_us.back() * 0 + [&]() {
        double s = 0;
        for (double v : rtt_us) s += v;
        return s / rtt_us.size();
    }();

    std::printf("  %-30s iters=%d payload=%zu  avg=%.1f us p50=%.1f p95=%.1f p99=%.1f  total=%lld ms\n",
                label, iterations, payload_size, avg, p50, p95, p99, total_ms);
    std::fflush(stdout);
}

void RunPipelineThroughput(const char* label, uint16_t port, size_t payload_size, int frames)
{
    RawTcpClient client;
    REQUIRE(client.Connect(port));

    const std::string payload = MakeEchoPayload(payload_size, 't');
    const std::string frame   = MakeEchoFrame(payload);

    std::atomic<int> received{0};
    std::thread rx([&]() {
        for (int i = 0; i < frames; ++i)
        {
            FrameRecv r = RecvFrame(client);
            if (r.ok && r.payload.size() == payload_size)
                received.fetch_add(1, std::memory_order_relaxed);
        }
    });

    const auto t0 = Clock::now();
    for (int i = 0; i < frames; ++i)
    {
        if (!client.SendAll(frame))
            break;
    }
    rx.join();
    const auto elapsed_us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();

    REQUIRE(received.load() == frames);

    const double bytes = static_cast<double>(frames) * static_cast<double>(payload_size);
    const double mb_s  = bytes / (elapsed_us / 1e6) / (1024.0 * 1024.0);
    const double msg_s = static_cast<double>(frames) / (elapsed_us / 1e6);

    std::printf("  %-30s frames=%d payload=%zu  %.1f ms  %.1f MB/s  %.0f msg/s\n",
                label, frames, payload_size, elapsed_us / 1000.0, mb_s, msg_s);
    std::fflush(stdout);
}

void RunConcurrentConnections(uint16_t port, int clients, int rtt_per_client, size_t payload_size)
{
    const std::string payload = MakeEchoPayload(payload_size, 'c');
    const std::string frame   = MakeEchoFrame(payload);
    std::atomic<int> ok{0};

    const auto t0 = Clock::now();
    std::vector<std::thread> threads;
    threads.reserve(clients);
    for (int c = 0; c < clients; ++c)
    {
        threads.emplace_back([&, c]() {
            RawTcpClient client;
            if (!client.Connect(port))
                return;

            // 每个连接使用不同内容的 payload，避免串包被误判为正确
            const std::string unique_payload =
                std::string("c" + std::to_string(c) + "-") + payload;
            const std::string unique_frame = MakeEchoFrame(unique_payload);

            for (int i = 0; i < rtt_per_client; ++i)
            {
                if (!client.SendAll(unique_frame))
                    return;
                FrameRecv r = RecvFrame(client);
                if (r.ok && r.payload == unique_payload)
                    ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads)
        t.join();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();

    REQUIRE(ok.load() == clients * rtt_per_client);
    const double qps = static_cast<double>(ok.load()) / (elapsed_ms / 1000.0);
    std::printf("  %-30s clients=%d rtt/client=%d payload=%zu  %lld ms  %.0f req/s\n",
                "concurrent ping-pong", clients, rtt_per_client, payload_size,
                static_cast<long long>(elapsed_ms), qps);
    std::fflush(stdout);
}

} // namespace

TEST_CASE("macrobench: 回环 TCP 回显延迟", "[macrobench][echo]")
{
    PrintBenchTitle("macrobench: ping-pong RTT");
    LoopbackServer server(2, true);
    REQUIRE(server.Start());

    RunPingPong("ping-pong 64B payload", server.port, 64, 500);
    RunPingPong("ping-pong 1KB payload", server.port, 1024, 500);

    server.Stop();
}

TEST_CASE("macrobench: 回环 TCP 流水线吞吐", "[macrobench][echo]")
{
    PrintBenchTitle("macrobench: pipelined throughput");
    LoopbackServer server(2, true);
    REQUIRE(server.Start());

    RunPipelineThroughput("pipeline 64B", server.port, 64, 2000);
    RunPipelineThroughput("pipeline 1KB", server.port, 1024, 2000);
    RunPipelineThroughput("pipeline 16KB", server.port, 16 * 1024, 500);
    RunPipelineThroughput("pipeline 64KB", server.port, 64 * 1024, 200);

    server.Stop();
}

TEST_CASE("macrobench: 回环 TCP 多连接并发", "[macrobench][echo]")
{
    PrintBenchTitle("macrobench: concurrent connections");
    LoopbackServer server(4, true);
    REQUIRE(server.Start());

    RunConcurrentConnections(server.port, 8, 50, 128);
    RunConcurrentConnections(server.port, 32, 20, 128);

    server.Stop();
}
