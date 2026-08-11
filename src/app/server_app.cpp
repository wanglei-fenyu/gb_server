#include "server_app.h"
#include "worker/worker_manager.h"
#include "misc/res_path.h"
#include "misc/process_io_context.h"
#include "middleware/redis/register_redis.h"
#include "middleware/postgres/register_postgresql.h"
#include <cxxopts.hpp>

// ---------------------------------------------------------------------------
// DefaultWorkerLogic — 默认工作线程逻辑
// ---------------------------------------------------------------------------
int DefaultWorkerLogic::OnStartup()
{
    LOG_INFO("{} (worker)", __FUNCTION__);
    return 0;
}
int DefaultWorkerLogic::OnUpdate(float /*elapsed*/) { return 0; }
int DefaultWorkerLogic::OnTick(float /*elapsed*/) { return 0; }
int DefaultWorkerLogic::OnCleanup()
{
    LOG_INFO("{} (worker)", __FUNCTION__);
    return 0;
}

// ---------------------------------------------------------------------------
// ServerApp — 服务器应用
// ---------------------------------------------------------------------------
ServerApp::ServerApp(int argc, char* argv[])
    : App(argc, argv)
{
    cxxopts::Options options("server", "game server");
    options.add_options()
        ("t,type", "process type", cxxopts::value<std::string>())
        ("r,res",  "resource path", cxxopts::value<std::string>());

    auto result = options.parse(argc, argv);

    if (result.count("type"))
    {
        std::string typeStr   = result["type"].as<std::string>();
        int         typeValue = std::stoi(typeStr);
        appType_              = (APP_TYPE)typeValue;
    }

    if (result.count("res"))
    {
        std::string res_path = result["res"].as<std::string>();
        ResPath::Instance()->SetResRootPath(res_path);
    }
}

int ServerApp::OnInit()
{
    // --- worker — 创建工作线程 ---
    auto* work_mng = gb::WorkerManager::Instance();
    auto  worker   = work_mng->CreateWorker(std::make_shared<DefaultWorkerLogic>(), gb::SWT_Normal);
    // 注册到 Router（Worker 自身已携带 service_type，此处保持显式注册便于后续扩展）
    gb::NetworkManager::Instance()->GetRouter().RegisterWorker(gb::SWT_Normal, worker);

    // --- network — 启动网络 ---
    auto [ip, port] = AppTypeMgr::Instance()->GetServerIpPort(appType_);
    std::string uri = ip + ":" + port;

    gb::ServerOptions opts;
    opts.keep_alive_time    = -1;
    opts.io_service_pool_size = 2;
    server_ = std::make_unique<gb::Server>(opts);

    server_->SetConnnectCallBack([](const gb::SessionPtr& session) {
        LOG_INFO("Accept:{}", session->remote_endpoint().address().to_string());
    });
    server_->SetCloseCallBack([](const gb::SessionPtr& session) {
        LOG_INFO("Close:{}", session->remote_endpoint().address().to_string());
    });

    gb::NetworkManager::Instance()->Init(server_.get());

    // 先启动 Server（Start 内同步创建 IO 池），子类 OnServerInit 才能取到
    // server_->GetIoServicePool() 的 io_context（HTTP 共享等）
    if (!server_->Start(uri))
    {
        LOG_ERROR("ServerApp::OnInit server start failed: {}", uri);
        return -1;
    }

    // 注册进程级共享 IO 池（Redis/PG 中间件每次轮询获取其中的 io_context）
    gb::ProcessIoContext::Set(server_->GetIoServicePool());

    // 子类钩子（此时 IO 池已就绪）
    if (int ret = OnServerInit(); ret != 0)
        return ret;

    return 0;
}

int ServerApp::OnStartup()
{
    auto* work_mng = gb::WorkerManager::Instance();
    for (auto& w : work_mng->GetWorkers())
    {
        if (w) w->OnStartup();
    }
    return 0;
}

int ServerApp::OnCleanup()
{
    auto* work_mng = gb::WorkerManager::Instance();
    for (auto& w : work_mng->GetWorkers())
    {
        if (w) w->OnCleanup();
    }
    return 0;
}

int ServerApp::OnUnInit() { return 0; }
