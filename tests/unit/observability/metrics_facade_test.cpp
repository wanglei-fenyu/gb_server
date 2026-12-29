#include "gb_base_prelude.h"
import gb.base.metrics;

// ============================================================================
// tests/unit/observability/metrics_facade_test.cpp — 门面渲染与构建信息
// ============================================================================
#include "common/test_common.h"


TEST_CASE("metrics_facade: 单例唯一且注入独立 Registry 可隔离", "[unit][facade]")
{
    auto& a = gb::metrics::Metrics::Instance();
    auto& b = gb::metrics::Metrics::Instance();
    REQUIRE(&a == &b);

    gb::metrics::Registry reg;
    gb::metrics::Metrics m(reg);
    REQUIRE(&m != &a);
    const std::string before = reg.Render();
    REQUIRE(before.find("gb_connections_total") == std::string::npos);
}

TEST_CASE("metrics_facade: Render 含 uptime/build_info/HELP 与分组指标", "[unit][facade]")
{
    gb::metrics::Registry reg;
    gb::metrics::Metrics m(reg);
    m.SetBuildInfo("game", "v1.2.3");
    m.Connections().OnAccepted(1);
    m.Messages().OnReceived(30, 10);

    const std::string out = m.Render();
    REQUIRE(out.find("# HELP gb_uptime_seconds Process uptime in seconds.") != std::string::npos);
    REQUIRE(out.find("# TYPE gb_uptime_seconds gauge") != std::string::npos);
    REQUIRE(out.find("gb_uptime_seconds ") != std::string::npos);
    REQUIRE(out.find("# HELP gb_build_info Build information.") != std::string::npos);
    REQUIRE(out.find("gb_build_info{app=\"game\",version=\"v1.2.3\"} 1") != std::string::npos);
    REQUIRE(out.find("gb_connections_total") != std::string::npos);
    REQUIRE(out.find("gb_messages_received_total") != std::string::npos);

    // RegisterHelp 幂等，重复调用不改变输出结构
    m.RegisterHelp();
    REQUIRE(m.Render().find("# HELP gb_build_info Build information.") != std::string::npos);
}

TEST_CASE("metrics_facade: build_info 标签转义", "[unit][facade]")
{
    gb::metrics::Registry reg;
    gb::metrics::Metrics m(reg);
    m.SetBuildInfo("a\"b\\c\nd", "v\"1");
    const std::string out = m.Render();
    REQUIRE(out.find("gb_build_info{app=\"a\\\"b\\\\c\\nd\",version=\"v\\\"1\"} 1") != std::string::npos);
}
