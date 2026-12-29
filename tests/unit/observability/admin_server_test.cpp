#include <climits>
#include <map>
#include <vector>
#include <iostream>
#include <atomic>
#include <spdlog/spdlog.h>
#include <memory>
#include <source_location>
#include <string_view>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <mutex>
#include <string.h>
#include <functional>
#include <asio.hpp>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <type_traits>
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
#include <charconv>
#include <cstdarg>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <chrono>
#include <cstdint>
#include <cstddef>

import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.net.base;
import gb.runtime.admin;
import gb.test.common;

// ============================================================================
// tests/unit/observability/admin_server_test.cpp — 运维管理面（admin HTTP）单元测试
//
// 覆盖 gb::AdminServer：
//   - /healthz /livez /readyz（就绪 200 / 未就绪 503 与逐项检查结果）
//   - Bearer token 鉴权（缺失/错误/错误 scheme → 401；正确 → 200）
//   - /metrics Prometheus 文本（内置 uptime/build_info + 注册表指标）
//   - /version 构建信息
//   - /admin/log/level 运行时调整日志级别（JSON body 与 query）
//   - 未知路径 404、Stop 幂等
// ============================================================================



using namespace testutil;

namespace
{

const std::string kTestToken = "unit-test-admin-token-0123456789";

struct HttpResponse
{
    int         status = 0;
    std::string body;
};

std::string ToLowerAscii(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// 最小同步 HTTP 客户端（只用于本机测试）：按 Content-Length 读取完整响应。
HttpResponse HttpCall(uint16_t port,
                      const std::string& method,
                      const std::string& target,
                      const std::string& auth_value = {},
                      const std::string& body = {})
{
    std::string raw = method + " " + target + " HTTP/1.1\r\n";
    raw += "Host: 127.0.0.1\r\n";
    raw += "Connection: close\r\n";
    if (!auth_value.empty())
        raw += "Authorization: " + auth_value + "\r\n";
    if (!body.empty() || method == "POST")
        raw += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    raw += "\r\n";
    raw += body;

    std::string    buffer;
    const auto     deadline = Clock::now() + std::chrono::seconds(5);
    Asio::io_context io;
    while (buffer.empty() && Clock::now() < deadline)
    {
        Asio::ip::tcp::socket sock(io);
        Asio::error_code      ec;
        sock.connect(Asio::ip::tcp::endpoint(Asio::ip::make_address("127.0.0.1"), port), ec);
        if (ec)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        Asio::write(sock, Asio::buffer(raw), ec);
        char chunk[4096];
        while (true)
        {
            const std::size_t n = sock.read_some(Asio::buffer(chunk), ec);
            if (ec || n == 0)
                break;
            buffer.append(chunk, n);

            const auto head_end = buffer.find("\r\n\r\n");
            if (head_end == std::string::npos)
                continue;
            const std::string lower = ToLowerAscii(buffer.substr(0, head_end));
            const auto        pos   = lower.find("content-length:");
            if (pos == std::string::npos)
                continue;
            const auto        line_end = lower.find("\r\n", pos);
            const std::string len_str  = lower.substr(
                pos + 15, line_end == std::string::npos ? std::string::npos : line_end - (pos + 15));
            const std::size_t content_len =
                static_cast<std::size_t>(std::strtoull(len_str.c_str(), nullptr, 10));
            if (buffer.size() >= head_end + 4 + content_len)
                break;
        }
        sock.close(ec);
        break;
    }

    HttpResponse resp;
    const auto   sep = buffer.find("\r\n\r\n");
    if (sep == std::string::npos)
        return resp;
    const std::string head = buffer.substr(0, sep);
    int               code = 0;
    if (std::sscanf(head.c_str(), "HTTP/%*d.%*d %d", &code) == 1)
        resp.status = code;
    resp.body = buffer.substr(sep + 4);
    return resp;
}

gb::ops::AdminEndpointConfig MakeCfg()
{
    gb::ops::AdminEndpointConfig cfg;
    cfg.enabled = true;
    cfg.ip      = "127.0.0.1";
    cfg.port    = 0; // 系统分配临时端口，避免测试端口冲突
    cfg.token   = kTestToken;
    return cfg;
}

void StartServerOrFail(gb::AdminServer& server, uint16_t& port)
{
    std::string err;
    REQUIRE(server.Start(MakeCfg(), "test-svc", 8, "v-test", "2026-01-01T00:00:00", err));
    port = server.Port();
    REQUIRE(port != 0);
}

} // namespace

TEST_CASE("admin_server: 存活与就绪探针", "[unit][admin]")
{
    gb::AdminServer server;
    server.AddReadyCheck("always", []() { return std::make_pair(true, std::string("ok")); });

    uint16_t port = 0;
    StartServerOrFail(server, port);

    auto r = HttpCall(port, "GET", "/healthz");
    REQUIRE(r.status == 200);
    REQUIRE(r.body.find("\"status\":\"ok\"") != std::string::npos);

    r = HttpCall(port, "GET", "/livez");
    REQUIRE(r.status == 200);
    REQUIRE(r.body.find("\"status\":\"ok\"") != std::string::npos);

    r = HttpCall(port, "GET", "/readyz");
    REQUIRE(r.status == 200);
    REQUIRE(r.body.find("\"status\":\"ready\"") != std::string::npos);
    REQUIRE(r.body.find("\"app\":\"test-svc\"") != std::string::npos);
    REQUIRE(r.body.find("\"name\":\"always\"") != std::string::npos);
    REQUIRE(r.body.find("\"ok\":true") != std::string::npos);

    server.Stop();
    REQUIRE_FALSE(server.IsRunning());
}

TEST_CASE("admin_server: 就绪检查失败返回 503 与逐项详情", "[unit][admin]")
{
    gb::AdminServer server;
    server.AddReadyCheck("config", []() { return std::make_pair(true, std::string("loaded")); });
    server.AddReadyCheck("redis", []() {
        return std::make_pair(false, std::string("connection refused"));
    });

    uint16_t port = 0;
    StartServerOrFail(server, port);

    auto r = HttpCall(port, "GET", "/readyz");
    REQUIRE(r.status == 503);
    REQUIRE(r.body.find("\"status\":\"not_ready\"") != std::string::npos);
    REQUIRE(r.body.find("\"name\":\"config\"") != std::string::npos);
    REQUIRE(r.body.find("\"name\":\"redis\"") != std::string::npos);
    REQUIRE(r.body.find("connection refused") != std::string::npos);
    REQUIRE(r.body.find("\"ok\":false") != std::string::npos);

    server.Stop();
}

TEST_CASE("admin_server: Bearer token 鉴权与 /metrics", "[unit][admin]")
{
    gb::AdminServer server;
    uint16_t        port = 0;
    StartServerOrFail(server, port);

    SECTION("缺少/错误/错误 scheme 的 Authorization 均返回 401")
    {
        auto r = HttpCall(port, "GET", "/metrics");
        REQUIRE(r.status == 401);
        REQUIRE(r.body.find("unauthorized") != std::string::npos);

        r = HttpCall(port, "GET", "/metrics", "Bearer wrong-token");
        REQUIRE(r.status == 401);

        r = HttpCall(port, "GET", "/metrics", "Basic " + kTestToken);
        REQUIRE(r.status == 401);

        r = HttpCall(port, "GET", "/metrics", kTestToken);
        REQUIRE(r.status == 401);
    }

    SECTION("正确 token 返回 Prometheus 文本与注册表指标")
    {
        // 注意：Catch2 每个 SECTION 会重跑外层代码，递增类断言放在本 SECTION 内保证基数确定
        gb::metrics::Registry::Instance().Inc("gb_test_admin_metrics_total", 2.0);

        auto r = HttpCall(port, "GET", "/metrics", "Bearer " + kTestToken);
        REQUIRE(r.status == 200);
        REQUIRE(r.body.find("gb_uptime_seconds") != std::string::npos);
        REQUIRE(r.body.find("gb_build_info{app=\"test-svc\",version=\"v-test\"} 1") != std::string::npos);
        REQUIRE(r.body.find("gb_test_admin_metrics_total 2") != std::string::npos);
    }

    server.Stop();
}

TEST_CASE("admin_server: /version 与 /admin/log/level", "[unit][admin]")
{
    gb::AdminServer server;
    uint16_t        port = 0;
    StartServerOrFail(server, port);

    const std::string original_level = gb::logcfg::CurrentLevelName();

    SECTION("/version 需要鉴权")
    {
        auto r = HttpCall(port, "GET", "/version");
        REQUIRE(r.status == 401);

        r = HttpCall(port, "GET", "/version", "Bearer " + kTestToken);
        REQUIRE(r.status == 200);
        REQUIRE(r.body.find("\"app\":\"test-svc\"") != std::string::npos);
        REQUIRE(r.body.find("\"app_type\":8") != std::string::npos);
        REQUIRE(r.body.find("\"version\":\"v-test\"") != std::string::npos);
        REQUIRE(r.body.find("\"build_time\":\"2026-01-01T00:00:00\"") != std::string::npos);
    }

    SECTION("运行时调整日志级别（JSON body 与 query）")
    {
        auto r = HttpCall(port, "POST", "/admin/log/level", "", "{\"level\":\"debug\"}");
        REQUIRE(r.status == 401);

        r = HttpCall(port, "POST", "/admin/log/level", "Bearer " + kTestToken, "{\"level\":\"debug\"}");
        REQUIRE(r.status == 200);
        REQUIRE(r.body.find("\"level\":\"debug\"") != std::string::npos);
        REQUIRE(gb::logcfg::CurrentLevelName() == "debug");

        r = HttpCall(port, "POST", "/admin/log/level?level=info", "Bearer " + kTestToken);
        REQUIRE(r.status == 200);
        REQUIRE(r.body.find("\"level\":\"info\"") != std::string::npos);
        REQUIRE(gb::logcfg::CurrentLevelName() == "info");
    }

    SECTION("非法请求返回 400")
    {
        auto r = HttpCall(port, "POST", "/admin/log/level", "Bearer " + kTestToken,
                          "{\"level\":\"verbose\"}");
        REQUIRE(r.status == 400);
        REQUIRE(r.body.find("无效的日志级别") != std::string::npos);

        r = HttpCall(port, "POST", "/admin/log/level", "Bearer " + kTestToken, "not-json");
        REQUIRE(r.status == 400);
        REQUIRE(r.body.find("JSON") != std::string::npos);
    }

    // 恢复原始级别，避免影响同进程其他用例
    std::string err;
    REQUIRE(gb::logcfg::SetRuntimeLevel(original_level, err));

    server.Stop();
}

TEST_CASE("admin_server: ParseLogLevelRequest 解析规则", "[unit][admin]")
{
    std::string level;
    std::string err;

    REQUIRE(gb::ParseLogLevelRequest("{\"level\":\"debug\"}", "", level, err));
    REQUIRE(level == "debug");

    REQUIRE(gb::ParseLogLevelRequest("  {\"level\":\"warn\"}  ", "", level, err));
    REQUIRE(level == "warn");

    REQUIRE(gb::ParseLogLevelRequest("", "foo=1&level=error", level, err));
    REQUIRE(level == "error");

    REQUIRE_FALSE(gb::ParseLogLevelRequest("", "", level, err));
    REQUIRE(err.find("缺少 level") != std::string::npos);

    err.clear();
    REQUIRE_FALSE(gb::ParseLogLevelRequest("not-json", "", level, err));
    REQUIRE(err.find("JSON") != std::string::npos);

    level.clear();
    err.clear();
    REQUIRE_FALSE(gb::ParseLogLevelRequest("{\"foo\":1}", "", level, err));
    REQUIRE(level.empty());

    // 查询串的 %XX 解码、'+'、trim 与空值跳过
    REQUIRE(gb::ParseLogLevelRequest("", "foo=1&level=%64ebug", level, err));
    REQUIRE(level == "debug");

    REQUIRE(gb::ParseLogLevelRequest("", "level=%77%61%72%6e", level, err));
    REQUIRE(level == "warn");

    REQUIRE(gb::ParseLogLevelRequest("", "level=+debug+", level, err));
    REQUIRE(level == "debug");

    REQUIRE(gb::ParseLogLevelRequest("", "level=&level=error", level, err));
    REQUIRE(level == "error");

    // 非法 / 残缺的 %XX 原样保留，不吞字符
    REQUIRE(gb::ParseLogLevelRequest("", "level=%ZZdebug", level, err));
    REQUIRE(level == "%ZZdebug");

    REQUIRE(gb::ParseLogLevelRequest("", "level=de%62ug%", level, err));
    REQUIRE(level == "debug%");

    REQUIRE_FALSE(gb::ParseLogLevelRequest("", "level=%20", level, err));
    REQUIRE(err.find("缺少 level") != std::string::npos);
}

TEST_CASE("admin_server: 未知路由 404 与 Stop 幂等", "[unit][admin]")
{
    gb::AdminServer server;
    uint16_t        port = 0;
    StartServerOrFail(server, port);

    auto r = HttpCall(port, "GET", "/no/such/path");
    REQUIRE(r.status == 404);
    REQUIRE(r.body.find("not found") != std::string::npos);

    REQUIRE(server.IsRunning());
    server.Stop();
    server.Stop(); // 幂等
    REQUIRE_FALSE(server.IsRunning());
}
