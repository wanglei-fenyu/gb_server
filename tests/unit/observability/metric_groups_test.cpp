#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string_view>
#include <asio.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <climits>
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
#include <string>
#include <thread>
#include <vector>

import gb.base.metrics;
import gb.test.common;

// ============================================================================
// tests/unit/observability/metric_groups_test.cpp — 指标分组类单元测试
//
// 覆盖：
//   - 各指标分组写入的指标名、标签与 # HELP 文本（对齐 Prometheus/Grafana 契约）
//   - 隔离 Registry 注入（不污染全局单例）
//   - Metrics 门面统一渲染 uptime / build_info / 分组指标
// ============================================================================



TEST_CASE("metric_groups: 基础设施指标分组写入与 HELP 登记", "[unit][metrics_group]")
{
    gb::metrics::Registry reg;
    gb::metrics::Metrics  m(reg);
    m.SetBuildInfo("test-app", "v1.2.3");

    m.Connections().OnAccepted(3);
    m.Connections().OnClosed(2);
    m.Connections().OnCleared();
    m.Messages().OnReceived(30, 100);
    m.Messages().OnSent(128);
    m.Messages().OnSendFailed();
    m.Messages().OnDropped("invalid_meta");
    m.Rpc().OnCallStarted();
    m.Rpc().OnCompleted(0.012);
    m.Rpc().OnTimeout();
    m.Rpc().OnCancelled();
    m.Rpc().OnFailed();
    m.Backpressure().SetPausedSessions(4);
    m.Redis().SetConnected(2);
    m.Redis().OnReconnectAttempt();
    m.Redis().OnReconnectSuccess();
    m.Pg().SetConnected(1);
    m.Pg().OnReconnectAttempt();
    m.Pg().OnReconnectSuccess();
    m.Nats().OnDisconnected();
    m.Nats().OnReconnected();
    m.Nats().OnPublished();
    m.Nats().OnDropped("no_handler");
    m.Nats().OnShardDispatchSkipped("response");
    m.Etcd().OnConnectFailure();
    m.Etcd().SetConnected(true);
    m.LuaReload().OnReload("ok");
    m.LuaReload().SetVersion("0", "src#abc", true);
    m.Auth().OnLoginFailed();
    m.Auth().OnRateLimited();
    m.ThreadPool().OnStarted(2);
    m.ThreadPool().OnSubmitted(3);
    m.ThreadPool().OnExecuted(0.004, 2);
    m.ThreadPool().OnDiscarded();

    REQUIRE(reg.CounterValue("gb_connections_total") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_connections_current") == Catch::Approx(0.0));
    REQUIRE(reg.CounterValue("gb_messages_received_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_messages_bytes_received_total") == Catch::Approx(130.0));
    REQUIRE(reg.CounterValue("gb_messages_bytes_sent_total") == Catch::Approx(128.0));
    REQUIRE(reg.CounterValue("gb_messages_dropped_total", {{"reason", "invalid_meta"}}) == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_rpc_calls_total") == Catch::Approx(1.0));
    REQUIRE(reg.HistogramCount("gb_rpc_duration_seconds") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_backpressure_paused_sessions") == Catch::Approx(4.0));
    REQUIRE(reg.GaugeValue("gb_nats_connected") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_nats_disconnects_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_nats_reconnects_total") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_etcd_connected") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_etcd_connect_failures_total") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_lua_version_info", {{"worker", "0"}, {"version", "src#abc"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_auth_login_failed_total") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_enabled") == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_threads") == Catch::Approx(2.0));
    REQUIRE(reg.GaugeValue("gb_thread_pool_pending_tasks") == Catch::Approx(2.0));
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_submitted_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_executed_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_thread_pool_tasks_discarded_total") == Catch::Approx(1.0));
    REQUIRE(reg.HistogramCount("gb_thread_pool_task_duration_seconds") == Catch::Approx(1.0));

    const std::string out = m.Render();
    REQUIRE(out.find("gb_uptime_seconds") != std::string::npos);
    REQUIRE(out.find("gb_build_info{app=\"test-app\",version=\"v1.2.3\"} 1") != std::string::npos);
    REQUIRE(out.find("# HELP gb_connections_total Total accepted TCP connections.") != std::string::npos);
    REQUIRE(out.find("# TYPE gb_rpc_duration_seconds histogram") != std::string::npos);
    REQUIRE(out.find("gb_nats_messages_dropped_total{reason=\"no_handler\"} 1") != std::string::npos);
    REQUIRE(out.find("# HELP gb_thread_pool_enabled") != std::string::npos);
}

TEST_CASE("metric_groups: 业务指标按实例独立构造并写共享注册表", "[unit][metrics_group]")
{
    gb::metrics::Registry reg;
    gb::metrics::GameMetrics    game(reg);
    gb::metrics::GatewayMetrics gateway(reg);
    gb::metrics::SceneMetrics   scene(reg);

    const gb::metrics::GameMetrics& const_game = game;
    const_game.OnClientMessageAccepted();
    game.OnClientMessageDropped("blacklisted");
    game.OnPlayerOffline("removed");

    gateway.OnPing();
    gateway.OnEcho();
    gateway.OnForward("TcpGame");
    gateway.OnDropped("player id mismatch");
    gateway.OnOfflineNotify("game", "sent");

    scene.SetInstances("1", 5);
    scene.SetPlayers("1", 42);
    scene.OnEnter();
    scene.OnLeave();
    scene.OnAction();
    scene.OnEnterForward();
    scene.OnDropped("wrong_owner");
    scene.OnOfflineIgnored();
    scene.OnOfflineRemoved();
    scene.OnPing();
    scene.OnHeartbeatTimeout("heartbeat_miss");

    REQUIRE(reg.CounterValue("gb_game_client_msg_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_game_client_msg_dropped_total", {{"reason", "blacklisted"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_game_player_offline_total", {{"result", "removed"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_gateway_forward_total", {{"target", "TcpGame"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_gateway_offline_notify_total",
                             {{"target", "game"}, {"result", "sent"}}) == Catch::Approx(1.0));
    REQUIRE(reg.GaugeValue("gb_scene_players", {{"worker", "1"}}) == Catch::Approx(42.0));
    REQUIRE(reg.CounterValue("gb_scene_msg_dropped_total", {{"reason", "wrong_owner"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_scene_ping_total") == Catch::Approx(1.0));
    REQUIRE(reg.CounterValue("gb_scene_heartbeat_timeout_total", {{"reason", "heartbeat_miss"}}) ==
            Catch::Approx(1.0));

    const std::string out = reg.Render();
    REQUIRE(out.find("# HELP gb_game_client_msg_total") != std::string::npos);
    REQUIRE(out.find("# HELP gb_gateway_ping_total") != std::string::npos);
    REQUIRE(out.find("# HELP gb_scene_instances") != std::string::npos);
}

TEST_CASE("metric_groups: 分片注册表并发写入与渲染互不干扰", "[unit][metrics_group]")
{
    gb::metrics::Registry reg;
    constexpr int         kThreads = 8;
    constexpr int         kLoops   = 500;

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&reg, t]
        {
            gb::metrics::GameMetrics    game(reg);
            gb::metrics::GatewayMetrics gateway(reg);
            gb::metrics::SceneMetrics   scene(reg);
            const std::string           worker = std::to_string(t);
            for (int i = 0; i < kLoops; ++i)
            {
                game.OnClientMessageAccepted();
                gateway.OnPing();
                scene.OnAction();
                reg.SetGauge("gb_worker_queue_depth", {{"worker", worker}}, static_cast<double>(i));
            }
        });
    }

    // 渲染与写入并发：Render 只做快照，不应阻塞或改写写入结果。
    for (int i = 0; i < 50; ++i)
        (void)reg.Render();

    for (auto& th : threads)
        th.join();

    const double expected = static_cast<double>(kThreads * kLoops);
    REQUIRE(reg.CounterValue("gb_game_client_msg_total") == Catch::Approx(expected));
    REQUIRE(reg.CounterValue("gb_gateway_ping_total") == Catch::Approx(expected));
    REQUIRE(reg.CounterValue("gb_scene_action_total") == Catch::Approx(expected));
    for (int t = 0; t < kThreads; ++t)
        REQUIRE(reg.GaugeValue("gb_worker_queue_depth", {{"worker", std::to_string(t)}}) ==
                Catch::Approx(kLoops - 1));

    const std::string out = reg.Render();
    REQUIRE(out.find("# HELP gb_game_client_msg_total") != std::string::npos);
    REQUIRE(out.find("gb_game_client_msg_total ") != std::string::npos);
    REQUIRE(out.find("# TYPE gb_worker_queue_depth gauge") != std::string::npos);
}
