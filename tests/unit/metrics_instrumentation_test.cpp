// ============================================================================
// tests/unit/metrics_instrumentation_test.cpp — 埋点指标单元测试
//
// 覆盖：
//   - TCP 连接/消息收发指标（真实 LoopbackServer + 原始 TCP 客户端）
//   - RPC 调用失败指标（无会话直接 Call → InvalidRequest）
// ============================================================================
#include "common/test_common.h"

#include "common/loopback_server.h"
#include "middleware/nats/nats_manager.h"
#include "network/rpc/rpc_call.h"
#include "observability/metrics.h"

#include <memory>
#include <string>
#include <vector>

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
