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
// tests/unit/observability/metrics_test.cpp — 轻量指标注册表单元测试
//
// 覆盖 gb::metrics::Registry：Counter 累加、Gauge 赋值、负值/空名忽略、
// Prometheus 文本格式、并发递增正确性。
// ============================================================================



TEST_CASE("metrics: Counter/Gauge 读写与渲染格式", "[unit][metrics]")
{
    auto& reg = gb::metrics::Registry::Instance();

    reg.Inc("gb_test_metrics_requests_total", 2.0);
    reg.Inc("gb_test_metrics_requests_total");
    REQUIRE(reg.CounterValue("gb_test_metrics_requests_total") == Catch::Approx(3.0));

    // 负增量与空指标名应被忽略
    reg.Inc("gb_test_metrics_requests_total", -5.0);
    reg.Inc("");
    REQUIRE(reg.CounterValue("gb_test_metrics_requests_total") == Catch::Approx(3.0));

    reg.SetGauge("gb_test_metrics_queue_depth", 7.5);
    REQUIRE(reg.GaugeValue("gb_test_metrics_queue_depth") == Catch::Approx(7.5));
    REQUIRE(reg.CounterValue("gb_test_metrics_no_such_metric") == Catch::Approx(0.0));

    const std::string text = reg.Render();
    REQUIRE(text.find("# TYPE gb_test_metrics_requests_total counter\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_requests_total 3\n") != std::string::npos);
    REQUIRE(text.find("# TYPE gb_test_metrics_queue_depth gauge\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_queue_depth 7.5\n") != std::string::npos);
}

TEST_CASE("metrics: 多线程并发递增不丢计数", "[unit][metrics]")
{
    auto&       reg   = gb::metrics::Registry::Instance();
    const char* name  = "gb_test_metrics_concurrent_total";
    const int   kThreads = 4;
    const int   kPerThread = 500;

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&reg, name, kPerThread]() {
            for (int i = 0; i < kPerThread; ++i)
                reg.Inc(name);
        });
    }
    for (auto& th : threads)
        th.join();

    REQUIRE(reg.CounterValue(name) == Catch::Approx(static_cast<double>(kThreads * kPerThread)));
}

TEST_CASE("metrics: 标签隔离、渲染格式与转义", "[unit][metrics]")
{
    auto& reg = gb::metrics::Registry::Instance();

    reg.Inc("gb_test_metrics_labeled_total", {{"method", "GET"}}, 3.0);
    reg.Inc("gb_test_metrics_labeled_total", {{"method", "POST"}}, 4.0);
    reg.SetGauge("gb_test_metrics_labeled_gauge", {{"worker", "0"}}, 2.0);
    reg.SetGauge("gb_test_metrics_labeled_gauge", {{"worker", "1"}}, 5.0);

    REQUIRE(reg.CounterValue("gb_test_metrics_labeled_total", {{"method", "GET"}}) ==
            Catch::Approx(3.0));
    REQUIRE(reg.CounterValue("gb_test_metrics_labeled_total", {{"method", "POST"}}) ==
            Catch::Approx(4.0));
    // 无标签查询不会命中带标签序列
    REQUIRE(reg.CounterValue("gb_test_metrics_labeled_total") == Catch::Approx(0.0));
    REQUIRE(reg.GaugeValue("gb_test_metrics_labeled_gauge", {{"worker", "1"}}) ==
            Catch::Approx(5.0));

    const std::string text = reg.Render();
    REQUIRE(text.find("gb_test_metrics_labeled_total{method=\"GET\"} 3\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_labeled_total{method=\"POST\"} 4\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_labeled_gauge{worker=\"0\"} 2\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_labeled_gauge{worker=\"1\"} 5\n") != std::string::npos);

    // 标签值中的引号、反斜杠、换行必须转义，避免注入/破坏文本格式
    reg.Inc("gb_test_metrics_escape_total", {{"path", std::string("a\"b\\c\nd")}}, 1.0);
    const std::string escaped = reg.Render();
    REQUIRE(escaped.find("gb_test_metrics_escape_total{path=\"a\\\"b\\\\c\\nd\"} 1\n") !=
            std::string::npos);
}

TEST_CASE("metrics: Histogram 观测、累积分桶与渲染", "[unit][metrics]")
{
    auto& reg = gb::metrics::Registry::Instance();

    reg.Observe("gb_test_metrics_rpc_seconds", 0.002); // <= 0.005
    reg.Observe("gb_test_metrics_rpc_seconds", 0.02);  // <= 0.025
    reg.Observe("gb_test_metrics_rpc_seconds", 20.0);  // > 10 -> +Inf
    reg.Observe("gb_test_metrics_rpc_seconds", -1.0);  // 非法负值忽略
    reg.Observe("gb_test_metrics_rpc_seconds", {{"worker", "1"}}, 0.0005);

    REQUIRE(reg.HistogramCount("gb_test_metrics_rpc_seconds") == Catch::Approx(3.0));
    REQUIRE(reg.HistogramCount("gb_test_metrics_rpc_seconds", {{"worker", "1"}}) ==
            Catch::Approx(1.0));
    REQUIRE(reg.HistogramCount("gb_test_metrics_no_such_hist") == Catch::Approx(0.0));

    const std::string text = reg.Render();
    REQUIRE(text.find("# TYPE gb_test_metrics_rpc_seconds histogram\n") != std::string::npos);
    // 累积分桶：0.001 为 0；0.005 为 1；0.025 为 2；+Inf 为 3
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_bucket{le=\"0.001\"} 0\n") !=
            std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_bucket{le=\"0.005\"} 1\n") !=
            std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_bucket{le=\"0.025\"} 2\n") !=
            std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_bucket{le=\"+Inf\"} 3\n") !=
            std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_sum 20.022\n") != std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_count 3\n") != std::string::npos);

    // 带标签的直方图：桶标签需与业务标签并存
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_bucket{worker=\"1\",le=\"0.001\"} 1\n") !=
            std::string::npos);
    REQUIRE(text.find("gb_test_metrics_rpc_seconds_count{worker=\"1\"} 1\n") !=
            std::string::npos);
}

TEST_CASE("metrics: HELP 文本、Reset 与类型冲突忽略", "[unit][metrics]")
{
    auto& reg = gb::metrics::Registry::Instance();

    reg.SetHelp("gb_test_metrics_help_total", "Test counter help text.");
    reg.Inc("gb_test_metrics_help_total");
    const std::string text = reg.Render();
    REQUIRE(text.find("# HELP gb_test_metrics_help_total Test counter help text.\n") !=
            std::string::npos);
    REQUIRE(text.find("# HELP gb_test_metrics_help_total Test counter help text.\n# TYPE "
                      "gb_test_metrics_help_total counter\n") != std::string::npos);

    // 同名跨类型写入应被忽略，不污染已有指标
    reg.Inc("gb_test_metrics_help_total", 5.0);
    REQUIRE(reg.CounterValue("gb_test_metrics_help_total") == Catch::Approx(6.0));
    reg.SetGauge("gb_test_metrics_help_total", 99.0);
    reg.Observe("gb_test_metrics_help_total", 1.0);
    REQUIRE(reg.CounterValue("gb_test_metrics_help_total") == Catch::Approx(6.0));
    REQUIRE(reg.GaugeValue("gb_test_metrics_help_total") == Catch::Approx(0.0));

    reg.Reset();
    REQUIRE(reg.CounterValue("gb_test_metrics_help_total") == Catch::Approx(0.0));
    REQUIRE(reg.Render().find("gb_test_metrics_help_total") == std::string::npos);

    // Reset 后同一指标名可重新以其他类型使用
    reg.SetGauge("gb_test_metrics_help_total", 1.5);
    REQUIRE(reg.GaugeValue("gb_test_metrics_help_total") == Catch::Approx(1.5));
}
