#include "LoginApp.h"
#include "app/types.h"
#include "misc/res_path.h"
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
    auto [http_ip, http_port_str] = AppTypeMgr::Instance()->GetServerIpPort(
        APP_LOGIN,
        #ifdef WIN32
        UIR_TYPE::UT_WIN_HTTP
        #else
        UIR_TYPE::UT_LINUX_HTTP
        #endif
    );
    uint16_t http_port = static_cast<uint16_t>(std::stoul(http_port_str));

    // HTTP 服务器 io_context 与 TCP 服务器共享（取 IO 池中的一个 worker 的 io_context）
    http_server_.external_io_context = &server_->GetIoServicePool()->GetIoService().second;
    http_server_.io_context_selector = [this]() -> gb::IoService& {
        return server_->GetIoServicePool()->GetIoService().second;
    };

    // 注册登录路由
    http_server_.config.address = http_ip;
    http_server_.config.port = http_port;
    http_server_.resource["^/api/login$"]["POST"] = [](std::shared_ptr<HttpServer::Response> res, std::shared_ptr<HttpServer::Request> req) {
        LOG_INFO("Login request: {}", req->content.string());
        res->write(R"({"code":0,"msg":"ok","data":{}})", {{"Content-Type", "application/json"}});
        res->send();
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

int LoginApp::OnCleanup()
{
    http_server_.stop();
    return ServerApp::OnCleanup();
}
