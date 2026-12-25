#include "LoginApp.h"
#include "app/types.h"
#include "misc/res_path.h"
#include "misc/util_string.h"
#include "network/http/json_response.h"
#include "network/http/register_http.h"

LoginApp::LoginApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int LoginApp::OnServerInit()
{
    LOG_INFO("LoginServer::OnServerInit");

    // ---- 注册 TCP 处理器（服务器间通信，预留 NATS）----
    // TODO: 注册服务器间通信的 TCP 处理器

    // ---- 启动 HTTP 服务器（面向客户端）----
    std::pair<std::string, std::string> endpoint;
    std::string                         cfg_err;
    if (!AppTypeMgr::Instance()->TryGetServerIpPort(
            APP_LOGIN,
            gb::config::EndpointKind::Http,
            endpoint, cfg_err))
    {
        LOG_ERROR("LoginServer: {}", cfg_err);
        return -1;
    }
    const std::string& http_ip = endpoint.first;
    uint16_t http_port = 0;
    if (!strutil::parse_port(endpoint.second, http_port))
    {
        LOG_ERROR("LoginServer: invalid http port \"{}\"", endpoint.second);
        return -1;
    }

    // HTTP 服务器 io_context 与 TCP 服务器共享（取 IO 池中的一个 worker 的 io_context）
    http_server_.external_io_context = &server_->GetIoServicePool()->GetIoService().second;
    http_server_.io_context_selector = [this]() -> gb::IoService& {
        return server_->GetIoServicePool()->GetIoService().second;
    };

    // 注册登录路由
    http_server_.config.address = http_ip;
    http_server_.config.port = http_port;
    http_server_.resource["^/api/login$"]["POST"] = [](std::shared_ptr<HttpServer::Response> res, std::shared_ptr<HttpServer::Request> req) {
        // 安全：禁止把请求体（含密码）写入日志，只记录来源地址
        LOG_INFO("POST /api/login from {}", req->remote_endpoint_address());
        gb::http::SendJson(res, gb::http::StatusCode::success_ok,
                           gb::http::DataResponse<gb::http::EmptyData>{0, "ok", {}});
    };

    // Lua 路由桥：挂载 default_resource 兜底 handler（须在 accept 之前）
    gb::http::HttpLuaBridge<gb::http::HTTP>::Instance().BindServer(&http_server_);

    try
    {
        http_server_.bind();
        http_server_.accept_and_run();
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("LoginServer failed to start HTTP server on {}:{}: {}", http_ip, http_port, e.what());
        http_server_.stop();
        return -1;
    }

    LOG_INFO("LoginServer HTTP listening on {}:{}", http_ip, http_port);
    return 0;
}

void LoginApp::OnStopNetwork()
{
    // 在 IO 线程排干前先关闭 HTTP 监听与连接（HTTP 与 TCP 共用 IO 池）
    http_server_.stop();
    ServerApp::OnStopNetwork();
}

int LoginApp::OnCleanup()
{
    http_server_.stop();
    return ServerApp::OnCleanup();
}
