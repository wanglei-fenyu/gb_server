/// =====================================================================
/// HTTP / HTTPS 模块集成测试（src/network/http/，Simple-Web-Server 移植）
///
/// 覆盖：
///   - 明文 Server<HTTP> + Client<HTTP>：GET / POST body 回显 / 自定义
///     请求头回显 / 404（default_resource 语义）
///   - 协程 CoRequest（async_simple Lazy）：resume 经 WorkerExecutor 投递
///     到 main_worker 队列，测试线程轮询 ProcessFrame 驱动
///   - HTTPS 单向 TLS：Server<HTTPS>(cert, key) 握手 + 数据通道；
///     开启 CA + host 校验（证书 SAN=server.example.com）时 IP 直连
///     应握手失败（负向路径，证明校验生效）
///
/// 线程模型：IoEnv 后台线程 run 一个 io_context，同时驱动
///   - server 的 external_io_context（accept/read/write）
///   - client 的 io_context（异步/协程请求，替换 ClientBase::io_context）
/// 同步 request() 内部自行 io_context->run()，无需外部驱动。
/// =====================================================================

#include <catch2/catch_all.hpp>

#ifdef CHECK
#undef CHECK
#endif

#include "network/http/server_http.hpp"
#include "network/http/server_https.hpp"
#include "network/http/client_http.hpp"
#include "network/http/client_https.hpp"
#include "network/http/status_code.hpp"

#include "test_common.h"

#include <asio.hpp>
#include <async_simple/coro/Lazy.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>

namespace
{

/// 项目根 = __FILE__ 上推 3 层（test/unit_tests/http_test.cpp → test/ → 根）
std::filesystem::path project_root()
{
    return std::filesystem::absolute(
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path());
}

/// 以 external_io_context 模式启动 HTTP 服务（非阻塞），返回监听端口。
/// io_ctx 需由外部线程运行（如 unit_test::IoEnv）。
unsigned short StartHttpServer(gb::http::Server<gb::http::HTTP>& server, asio::io_context& io_ctx)
{
    server.config.address          = "127.0.0.1";
    server.config.port             = 0;
    server.external_io_context     = &io_ctx;
    auto port                      = server.bind();
    server.accept_and_run();
    return port;
}

} // namespace

TEST_CASE("HTTP 明文同步请求 GET/POST/404", "[http][middleware]")
{
    unit_test::IoEnv env; // 后台线程 run io_ctx，驱动 server 的 IO

    gb::http::Server<gb::http::HTTP> server;

    // GET /api/ping → 200 "pong"
    server.resource["^/api/ping$"]["GET"] = [](auto res, auto /*req*/) {
        res->write(gb::http::StatusCode::success_ok, "pong", {{"Content-Type", "text/plain"}});
        res->send();
    };
    // POST /api/echo → 回显请求 body
    server.resource["^/api/echo$"]["POST"] = [](auto res, auto req) {
        res->write(gb::http::StatusCode::success_ok, req->content.string(), {{"Content-Type", "text/plain"}});
        res->send();
    };
    // GET /api/header → 回显请求头 X-Test
    server.resource["^/api/header$"]["GET"] = [](auto res, auto req) {
        auto it = req->header.find("X-Test");
        res->write(gb::http::StatusCode::success_ok,
                   it != req->header.end() ? it->second : "(none)",
                   {{"Content-Type", "text/plain"}});
        res->send();
    };
    // 未匹配路由 → default_resource（404 语义）
    server.default_resource["GET"] = [](auto res, auto /*req*/) {
        res->write(gb::http::StatusCode::client_error_not_found, "not found", {{"Content-Type", "text/plain"}});
        res->send();
    };

    auto port = StartHttpServer(server, env.io_ctx);

    gb::http::Client<gb::http::HTTP> client("127.0.0.1:" + std::to_string(port));
    client.config.timeout         = 5;
    client.config.timeout_connect = 5;

    // ── GET 基础响应 ──
    auto resp = client.request("GET", "/api/ping");
    REQUIRE(resp != nullptr);
    REQUIRE(resp->status_code == "200 OK");
    REQUIRE(resp->content.string() == "pong");

    // ── POST body 回显 ──
    auto resp2 = client.request("POST", "/api/echo", "hello http", {{"Content-Type", "text/plain"}});
    REQUIRE(resp2 != nullptr);
    REQUIRE(resp2->status_code == "200 OK");
    REQUIRE(resp2->content.string() == "hello http");

    // ── 自定义请求头回显 ──
    auto resp3 = client.request("GET", "/api/header", "", {{"X-Test", "abc123"}});
    REQUIRE(resp3 != nullptr);
    REQUIRE(resp3->status_code == "200 OK");
    REQUIRE(resp3->content.string() == "abc123");

    // ── 未匹配路由 → 404 ──
    auto resp4 = client.request("GET", "/api/no_such_route");
    REQUIRE(resp4 != nullptr);
    REQUIRE(resp4->status_code == "404 Not Found");
    REQUIRE(resp4->content.string() == "not found");

    server.stop();
}

TEST_CASE("HTTP 协程 CoRequest", "[http][middleware]")
{
    unit_test::IoEnv env; // server + client 共用（后台线程驱动 IO）

    gb::http::Server<gb::http::HTTP> server;
    server.resource["^/api/ping$"]["GET"] = [](auto res, auto /*req*/) {
        res->write(gb::http::StatusCode::success_ok, "pong", {{"Content-Type", "text/plain"}});
        res->send();
    };

    auto port = StartHttpServer(server, env.io_ctx);

    gb::http::Client<gb::http::HTTP> client("127.0.0.1:" + std::to_string(port));
    client.config.timeout = 5;
    // 异步/协程请求需要外部驱动 io_context：替换为 env 的 io_ctx（后台线程 run）
    client.io_context = std::shared_ptr<asio::io_context>(&env.io_ctx, [](asio::io_context*) {});

    std::atomic<bool>  finished{false};
    std::string        got_status;
    std::string        got_body;

    // 协程体：co_await CoRequest，完成后置 finished（resume 经 WorkerExecutor
    // 投递到 main_worker 队列，由测试线程轮询 ProcessFrame 驱动）
    auto coro = [&]() -> async_simple::coro::Lazy<void> {
        auto resp = co_await client.CoRequest("GET", "/api/ping");
        if (resp)
        {
            got_status = resp->status_code;
            got_body   = resp->content.string();
        }
        finished.store(true, std::memory_order_release);
    };

    auto lazy = coro();
    // 同步执行到第一个挂起点（发起请求），随后由 env 线程 + worker 轮询驱动；
    // 协程完成时 resume 经 WorkerExecutor 投递 main_worker 队列，不依赖此回调。
    lazy.start([](async_simple::Try<void>&& /*unused*/) {});

    REQUIRE(unit_test::WaitWorkerFlag(gb::WorkerManager::Instance()->GetMainWorker(), finished, 5000));
    REQUIRE(got_status == "200 OK");
    REQUIRE(got_body == "pong");

    server.stop();
}

TEST_CASE("HTTP 异步 handler set_async + 自动发送路径", "[http][middleware]")
{
    unit_test::IoEnv env;

    gb::http::Server<gb::http::HTTP> server;

    // 异步 handler：set_async() 后 handler 返回不自动发送；
    // detach 线程模拟慢操作（查库等），完成后手动 send()。
    // IO 线程在 handler 返回后立即空闲，可继续服务其它连接。
    server.resource["^/api/async$"]["GET"] = [](std::shared_ptr<gb::http::Server<gb::http::HTTP>::Response> res, auto /*req*/) {
        res->set_async();
        std::thread([res]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); // 模拟慢操作
            res->write(gb::http::StatusCode::success_ok, "async-done", {{"Content-Type", "text/plain"}});
            res->send();
        }).detach();
    };

    // 自动发送路径：handler 不手动 send，Response 析构时框架兜底发送
    server.resource["^/api/auto$"]["GET"] = [](auto res, auto /*req*/) {
        res->write(gb::http::StatusCode::success_ok, "auto-sent", {{"Content-Type", "text/plain"}});
    };

    auto port = StartHttpServer(server, env.io_ctx);

    gb::http::Client<gb::http::HTTP> client("127.0.0.1:" + std::to_string(port));
    client.config.timeout         = 5;
    client.config.timeout_connect = 5;

    // 异步 handler：响应由后台线程发出，框架未自动发送
    auto resp = client.request("GET", "/api/async");
    REQUIRE(resp != nullptr);
    REQUIRE(resp->status_code == "200 OK");
    REQUIRE(resp->content.string() == "async-done");

    // 自动发送路径：handler 不 send，Response 析构时兜底发送
    auto resp2 = client.request("GET", "/api/auto");
    REQUIRE(resp2 != nullptr);
    REQUIRE(resp2->status_code == "200 OK");
    REQUIRE(resp2->content.string() == "auto-sent");

    server.stop();
}

TEST_CASE("HTTPS 单向 TLS 握手 + 数据 + 校验失败路径", "[http][middleware]")
{
    namespace fs = std::filesystem;

    auto root      = project_root();
    auto cert_file = root / "res" / "ssl" / "server.crt";
    auto key_file  = root / "res" / "ssl" / "server.key";
    auto ca_file   = root / "res" / "ssl" / "ca.crt";
    REQUIRE(fs::exists(cert_file));
    REQUIRE(fs::exists(key_file));
    REQUIRE(fs::exists(ca_file));

    unit_test::IoEnv env;

    gb::http::Server<gb::http::HTTPS> server(cert_file.string(), key_file.string());
    server.config.address = "127.0.0.1";
    server.config.port    = 0;
    server.resource["^/api/ping$"]["GET"] = [](auto res, auto /*req*/) {
        res->write(gb::http::StatusCode::success_ok, "secure-pong", {{"Content-Type", "text/plain"}});
        res->send();
    };
    server.external_io_context = &env.io_ctx;
    auto port                  = server.bind();
    server.accept_and_run();

    auto endpoint = "127.0.0.1:" + std::to_string(port);

    // ── 正向：TLS 握手成功 + 加密数据通道（跳过校验，IP 直连）──
    {
        gb::http::Client<gb::http::HTTPS> client(endpoint, false);
        client.config.timeout         = 5;
        client.config.timeout_connect = 5;

        auto resp = client.request("GET", "/api/ping");
        REQUIRE(resp != nullptr);
        REQUIRE(resp->status_code == "200 OK");
        REQUIRE(resp->content.string() == "secure-pong");
    }

    // ── 负向：开启 CA + host 校验（证书 SAN = server.example.com，
    //     与 127.0.0.1 不匹配 → 握手失败 → 同步 request 抛异常）──
    {
        gb::http::Client<gb::http::HTTPS> client(endpoint, true, "", "", ca_file.string());
        client.config.timeout         = 5;
        client.config.timeout_connect = 5;

        REQUIRE_THROWS(client.request("GET", "/api/ping"));
    }

    server.stop();
}
