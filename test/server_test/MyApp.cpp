#include "MyApp.h"
#include "test.h"
#include "bench.h"
#include "worker/worker_manager.h"
#include "misc/res_path.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "cxxopts.hpp"
#include "../../src/misc/singleton.h"

/// MT_EchoBench echo 处理器（worker 线程执行）：原样回发，测试全链路吞吐
void EchoBenchHandler(const gb::SessionPtr& session, TestMsg msg)
{
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.type           = gb::MT_EchoBench;
    meta.user_unique_id = msg.index();
    session->Send(&meta, &msg);
}

 MyApp::MyApp(int argc, char* argv[]) :
    App(argc, argv)
{
	cxxopts::Options options("client", "clien start");
    options.add_options()
        ("t,type", "process type",cxxopts::value<std::string>())
        ("r,res", "resource path", cxxopts::value<std::string>())
        ("bench", "ping-pong benchmark duration in seconds (0 = off)", cxxopts::value<int>()->default_value("0"))
        ("bench-batch", "benchmark batch size (messages in flight, default 1)", cxxopts::value<int>()->default_value("1"))
        ("echobench", "full-stack echo benchmark duration in seconds (0 = off): network + protobuf + worker echo", cxxopts::value<int>()->default_value("0"));

    auto result = options.parse(argc, argv);

    if (result.count("type"))
    {
        // 将type字符串转为int后转为APP_TYPE枚举值
        std::string typeStr   = result["type"].as<std::string>();
        int         typeValue = std::stoi(typeStr);
        appType_              = (APP_TYPE)typeValue;
    }

    if (result.count("res"))
    {
        std::string res_path = result["res"].as<std::string>();
        ResPath::Instance()->SetResRootPath(res_path);
    }

    bench_config_.seconds = result["bench"].as<int>();
    bench_config_.enabled = bench_config_.seconds > 0;
    bench_config_.batch   = result["bench-batch"].as<int>();
    echobench_sec_        = result["echobench"].as<int>();

}

int MyApp::OnInit()
{
    gb::WorkerManager* work_mng = gb::WorkerManager::Instance();

    if (bench_config_.enabled)
    {
        // ping-pong 压测模式：2 个纯队列 worker，不启动网络层
        bench_w0_ = work_mng->CreateWorker(std::make_shared<gb_bench::PingPongLogic>(), gb::SWT_Normal);
        bench_w1_ = work_mng->CreateWorker(std::make_shared<gb_bench::PingPongLogic>(), gb::SWT_Normal);
        gb::NetworkManager::Instance()->GetRouter().RegisterWorker(gb::SWT_Normal, bench_w0_);
        gb::NetworkManager::Instance()->GetRouter().RegisterWorker(gb::SWT_Normal, bench_w1_);
        return 0;
    }

    auto narmal_worker = work_mng->CreateWorker(std::make_shared<NormalWorkerLogic>(), gb::SWT_Normal);
    gb::NetworkManager::Instance()->GetRouter().RegisterWorker(gb::SWT_Normal, narmal_worker);

    
	auto [ip, port] = AppTypeMgr::Instance()->GetServerIpPort();
	std::string uir = ip + ":" + port;
	gb::ServerOptions options;
    options.keep_alive_time = -1;
    options.transport_type  = gb::TRANSPORT_TYPE::KCP;
    options.io_service_pool_size = 3;
    server_ = std::make_unique<gb::Server>(options);

    server_->SetConnnectCallBack([](const gb::SessionPtr& session) {
        LOG_INFO("Accept:{}", session->remote_endpoint().address().to_string());
    });
    server_->SetCloseCallBack([](const gb::SessionPtr& session) {
        LOG_INFO("Close:{}", session->remote_endpoint().address().to_string());
    });
    gb::NetworkManager::Instance()->Init(server_.get());
    Test_Register();

    if (echobench_sec_ > 0)
    {
        // 注册 echo 处理器（网络路径：IO → Router → worker → echo 回发）
        gb::NetworkManager::Instance()->Listen(gb::MT_EchoBench, EchoBenchHandler, "TestMsg");
        // 计时：到时自动优雅退出
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::seconds(echobench_sec_));
            gb::WorkerManager::Instance()->PostToMain([this]() { Stop(); });
        }).detach();
    }

    server_->Start(uir);
    return 0;
}

int MyApp::OnStartup()
{
    gb::WorkerManager* work_mng = gb::WorkerManager::Instance();
    auto               workers  = work_mng->GetWorkers();
    for (auto worker : workers)
    {
        if (worker)
        {
			worker->OnStartup();
        }
    }

    if (bench_config_.enabled)
    {
        gb_bench::StartPingPong(bench_w0_, bench_w1_, bench_config_.seconds, bench_config_.batch, [this]() { Stop(); });
    }
    return 0;
}

int MyApp::OnUpdate(float elapsed)
{
    return 0;
}

int MyApp::OnTick(float /*elapsed*/)
{
    return 0;

}

int MyApp::OnCleanup()
{
    gb::WorkerManager* work_mng = gb::WorkerManager::Instance();
    auto               workers  = work_mng->GetWorkers();
    for (auto worker : workers)
    {
        if (worker)
            worker->OnCleanup();;
    }
    return 0;
}

int MyApp::OnUnInit()
{
    return 0;
}

void MyApp::init_http()
{
}

int NormalWorkerLogic::OnStartup()
{
    LOG_INFO(__FUNCTION__);
    gb::NetworkManager::Instance()->GetRouter().BindSingleEntity(1111, gb::WorkerManager::Instance()->GetCurWorker()->GetIndex());
    return 0;
}

int NormalWorkerLogic::OnUpdate(float elapsed)
{
    return 0;
}

int NormalWorkerLogic::OnTick(float /*elapsed*/)
{
    return 0;
}

int NormalWorkerLogic::OnCleanup()
{
    LOG_INFO(__FUNCTION__);
    return 0;
}
