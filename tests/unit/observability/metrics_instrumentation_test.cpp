#include <algorithm>
#include <array>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string_view>
#include <asio.hpp>
#include <nats/nats.h>
#include <unordered_map>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <functional>
#include <tuple>
#include <type_traits>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>
#include <asio/steady_timer.hpp>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <utility>
#include <unordered_set>
#include <coroutine>
#include <optional>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <limits>
#include <async_simple/Executor.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <asio/ssl.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <climits>
#include <iostream>
#include <cassert>
#include <shared_mutex>
#include <string.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <deque>
#include <ikcp.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstddef>

import gb.base.metrics;
import gb.middleware.nats;
import gb.runtime.network;
import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/observability/metrics_instrumentation_test.cpp — 埋点指标单元测试
//
// 覆盖：
//   - TCP 连接/消息收发指标（真实 LoopbackServer + 原始 TCP 客户端）
//   - RPC 调用失败指标（无会话直接 Call → InvalidRequest）
// ============================================================================



using namespace testutil;

TEST_CASE("metrics: TCP 连接与消息收发埋点", "[unit][metrics_inst]")
{
    auto& reg = gb::metrics::Registry::Instance();

    const double conn_before   = reg.CounterValue("gb_connections_total");
    const double recv_before   = reg.CounterValue("gb_messages_received_total");
    const double sent_before   = reg.CounterValue("gb_messages_sent_total");
    const double rbytes_before = reg.CounterValue("gb_messages_bytes_received_total");
    const double sbytes_before = reg.CounterValue("gb_messages_bytes_sent_total");

    LoopbackServer server(2, true);
    REQUIRE(server.Start());

    RawTcpClient client;
    REQUIRE(client.Connect(server.port));

    // 1) 连接建立：accept 计数 +1，当前连接数 ≥ 1
    REQUIRE(WaitUntil([&]() {
        return reg.CounterValue("gb_connections_total") >= conn_before + 1;
    }, 3000));
    REQUIRE(WaitUntil([&]() { return reg.GaugeValue("gb_connections_current") >= 1.0; }, 3000));

    // 2) 收发一条消息：LoopbackServer 原样回显
    gb::Meta meta{};
    const std::string payload = "metrics-payload"; // 15 字节
    const std::string frame   = BuildFrame(&meta, payload);
    REQUIRE(client.SendAll(frame));

    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 1; }, 3000));
    REQUIRE(WaitUntil([&]() { return reg.CounterValue("gb_messages_sent_total") >= sent_before + 1; }, 3000));

    // 读完回显帧，确保发送链路完整（on_sent 已触发）
    std::string        echoed;
    const size_t       expected_size = sizeof(gb::MessageHeader) + sizeof(gb::Meta) + payload.size();
    REQUIRE(client.RecvExact(echoed, expected_size));

    REQUIRE(reg.CounterValue("gb_messages_received_total") == Catch::Approx(recv_before + 1));
    REQUIRE(reg.CounterValue("gb_messages_bytes_received_total") ==
            Catch::Approx(rbytes_before + static_cast<double>(sizeof(gb::Meta) + payload.size())));
    REQUIRE(reg.CounterValue("gb_messages_sent_total") == Catch::Approx(sent_before + 1));
    REQUIRE(reg.CounterValue("gb_messages_bytes_sent_total") ==
            Catch::Approx(sbytes_before + static_cast<double>(expected_size)));

    // 3) 断开连接：当前连接数回落
    client.Close();
    REQUIRE(WaitUntil([&]() { return server.close_count.load() >= 1; }, 3000));
    REQUIRE(WaitUntil([&]() { return reg.GaugeValue("gb_connections_current") == Catch::Approx(0.0); }, 3000));
}

TEST_CASE("metrics: RPC 未发起成功时计入 gb_rpc_failed_total", "[unit][metrics_inst]")
{
    auto& reg = gb::metrics::Registry::Instance();
    const double failed_before = reg.CounterValue("gb_rpc_failed_total");

    gb::RpcCallPtr  call = std::make_shared<gb::RpcCall>();
    gb::RpcErrorCode observed = gb::RpcErrorCode::None;
    bool             called = false;
    call->SetCallBack([&](gb::RpcErrorCode err) {
        called   = true;
        observed = err;
    });

    gb::Meta meta{};
    call->Call(meta); // 无 session / timer → InvalidRequest

    REQUIRE(called);
    REQUIRE(observed == gb::RpcErrorCode::InvalidRequest);
    REQUIRE(reg.CounterValue("gb_rpc_failed_total") == Catch::Approx(failed_before + 1));
}

TEST_CASE("metrics: NATS 未连接时发布计入 dropped", "[unit][metrics_inst]")
{
    auto*  mgr = gb::NatsManager::Instance();
    auto&  reg = gb::metrics::Registry::Instance();
    if (!mgr->IsConnected())
    {
        const double dropped_before = reg.CounterValue("gb_nats_messages_dropped_total");
        gb::Meta     meta{};
        mgr->Publish("gb.test.metrics", meta, std::vector<uint8_t>{});
        REQUIRE(reg.CounterValue("gb_nats_messages_dropped_total") ==
                Catch::Approx(dropped_before + 1));
        REQUIRE(reg.GaugeValue("gb_nats_connected") == Catch::Approx(0.0));
    }
    else
    {
        SUCCEED("NATS already connected in this process, skip disconnected publish check");
    }
}

TEST_CASE("metrics: Worker 线程 CPU/帧耗时/任务速率每 1s 窗口输出", "[unit][metrics_inst]")
{
    auto& reg = gb::metrics::Registry::Instance();
    gb::Worker worker;
    worker.Init(0, 99);
    worker.OnStart();
    const std::string w = "99";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
    int posted = 0;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (posted < 20 && worker.Post([]() {}))
            ++posted;
        worker.ProcessFrame(0.005f);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const std::string rendered = reg.Render();
    REQUIRE(rendered.find("gb_worker_cpu_percent{worker=\"99\"}") != std::string::npos);
    REQUIRE(rendered.find("gb_worker_tasks_per_second{worker=\"99\"}") != std::string::npos);
    REQUIRE(rendered.find("gb_worker_frame_avg_ms{worker=\"99\"}") != std::string::npos);
    REQUIRE(rendered.find("gb_worker_frame_max_ms{worker=\"99\"}") != std::string::npos);

    const double cpu = reg.GaugeValue("gb_worker_cpu_percent", {{"worker", w}});
    const double tps = reg.GaugeValue("gb_worker_tasks_per_second", {{"worker", w}});
    const double avg = reg.GaugeValue("gb_worker_frame_avg_ms", {{"worker", w}});
    const double max = reg.GaugeValue("gb_worker_frame_max_ms", {{"worker", w}});
    REQUIRE(posted == 20);
    REQUIRE(cpu >= 0.0);
    REQUIRE(cpu <= 100.0);
    REQUIRE(tps > 0.0);
    REQUIRE(avg >= 0.0);
    REQUIRE(max >= avg);
    worker.Stop();
}
