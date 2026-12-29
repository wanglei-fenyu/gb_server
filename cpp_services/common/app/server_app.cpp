#include "log/log.h"
#include "server_app.h"
#include "worker/worker_manager.h"
#include "misc/res_path.h"
#include "misc/config_loader.h"
#include "misc/runtime_config.h"
#include "misc/process_io_context.h"
#include "misc/util_string.h"
#include "network/router/message_catalog.h"
#include "middleware/nats/nats_manager.h"
#include "log/log_config.h"
#include "observability/admin_config.h"
#include "observability/metrics_facade.h"
#include "worker/thread_pool_scheduler.h"
#include "script/lua_reload.h"
#include "middleware/redis/register_redis.h"
#include "middleware/postgres/register_postgresql.h"
#include "middleware/mongodb/mongo_manager.h"
#include "middleware/mongodb/mongo_config_loader.h"
#include <cxxopts.hpp>
#include <charconv>
#include <filesystem>
#include <utility>

#ifndef GB_GIT_SHA
#define GB_GIT_SHA "unknown"
#endif
#ifndef GB_BUILD_TIME
#define GB_BUILD_TIME __DATE__ " " __TIME__
#endif

// ---------------------------------------------------------------------------
// DefaultWorkerLogic — 默认工作线程逻辑
// ---------------------------------------------------------------------------
int DefaultWorkerLogic::OnStartup()
{
    gb::log::Info(std::source_location::current(), "{} (worker)", __FUNCTION__);
    return 0;
}
int DefaultWorkerLogic::OnUpdate(float /*elapsed*/) { return 0; }
int DefaultWorkerLogic::OnTick(float /*elapsed*/) { return 0; }
int DefaultWorkerLogic::OnCleanup()
{
    gb::log::Info(std::source_location::current(), "{} (worker)", __FUNCTION__);
    return 0;
}

// ---------------------------------------------------------------------------
// ServerApp — 配置引导与逻辑 Worker 扩展点
// ---------------------------------------------------------------------------
std::shared_ptr<gb::IWorkerLogic> ServerApp::CreateWorkerLogic(size_t /*shard_index*/,
                                                               size_t /*shard_count*/)
{
    return std::make_shared<DefaultWorkerLogic>();
}

bool ServerApp::BootstrapConfig()
{
    std::string err;
    const std::string yml = ResPath::Instance()->FindResPath("config/config.yml");
    if (!gb::config::LoadRuntimeConfig(yml, runtime_, err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", err);
        return false;
    }
    catalog_ = std::make_shared<gb::net::MessageCatalog>();
    const std::string ids = ResPath::Instance()->FindResPath("config/message_ids.yml");
    if (!catalog_->Load(ids, err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", err);
        return false;
    }
    // 清单自校验：跨进程段位字段完整、同段位路由规则一致、app 在 service_types 登记。
    // 段位路由不再有第二份表，配歪了直接启动失败。
    if (!catalog_->ValidateRoutes(runtime_.ServiceNames(), err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", err);
        return false;
    }
    if (!catalog_->ApplyBlacklist(runtime_.blacklist.types, runtime_.blacklist.segments, err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", err);
        return false;
    }
    gb::log::Info(std::source_location::current(), "ServerApp: runtime config ok messages={} stride={} services={}",
             catalog_->Entries().size(), catalog_->Stride(), runtime_.ServiceNames().size());
    return true;
}

void ServerApp::BootstrapServices()
{
    auto* loader = gb::config::ConfigLoader::Instance();
    std::string err;

    // NATS：所有 C++ 服务统一连接（外部依赖不可达只告警，不阻断启动）
    std::string nats_url;
    if (loader->GetString("nats.url", nats_url, err, false) && !nats_url.empty())
    {
        if (const int rc = gb::NatsManager::Instance()->Connect(nats_url); rc != 0)
            gb::log::Warn(std::source_location::current(), "ServerApp: NATS 连接失败 url={} code={}", nats_url, rc);
        else
            gb::log::Info(std::source_location::current(), "ServerApp: NATS connected url={}", nats_url);
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: nats.url 未配置，跳过 NATS 连接");
    }

    // etcd：结构化注册（lease + keepalive + 组键），失败只告警
    std::string etcd_url;
    if (!loader->GetString("etcd.url", etcd_url, err, false) || etcd_url.empty())
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: etcd.url 未配置，跳过服务注册");
        return;
    }
    gb::ServiceRegistry::Options opts;
    opts.etcd_url = etcd_url;
    opts.ttl_sec  = 10;
    if (!registry_.Start(opts, err))
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
        return;
    }

    gb::ServiceInstance inst;
    inst.service  = AppTypeMgr::Instance()->GetAppName(appType_);
    inst.app_type = appType_;
    inst.instance = loader->InstanceId();
    // 分组与权重由启动参数声明：只有 game / gateway 参与分组；权重只有 game 生效。
    const bool grouped = (appType_ == APP_GAME || appType_ == APP_GATEWAY);
    inst.group = grouped ? group_ : -1;

    // 每个服务按 service_types.kinds 填齐自己的地址字段（统一为 host:port，
    // 与 Go 侧一致）；没有该类端点就留空串，不写假地址。
    auto fill_addr = [&](gb::config::EndpointKind kind, std::string& out) {
        // 未在 service_types.kinds 声明的端点直接留空（如 game 无 http），
        // 不做可选探测以免把「未声明」误报成配置错误日志。
        if (!loader->HasEndpointKind(static_cast<int>(appType_), kind))
            return;
        std::pair<std::string, std::string> ep;
        std::string ep_err;
        if (AppTypeMgr::Instance()->TryGetServerIpPort(appType_, kind, ep, ep_err))
            out = ep.first + ":" + ep.second;
    };
    fill_addr(gb::config::EndpointKind::Tcp, inst.tcp_addr);
    fill_addr(gb::config::EndpointKind::Kcp, inst.kcp_addr);
    fill_addr(gb::config::EndpointKind::Http, inst.http_addr);
    fill_addr(gb::config::EndpointKind::Admin, inst.admin_addr);
    // capacity 只对 game 有意义（玩家容量选址），其它服务保持 0，避免把
    // capacity_per_game 撒到 db / scene / gateway 上造成语义不一致。
    if (appType_ == APP_GAME)
    {
        inst.capacity = runtime_.player_route.capacity_per_game;
        inst.weight   = weight_;
    }
    if (!registry_.Register(inst, err))
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
    else
        gb::log::Info(std::source_location::current(), "ServerApp: etcd registered {}[{}] group={} weight={} tcp={} kcp={} http={} admin={}",
                 inst.service, inst.instance, inst.group, inst.weight,
                 inst.tcp_addr, inst.kcp_addr, inst.http_addr, inst.admin_addr);
}

// ---------------------------------------------------------------------------
// ServerApp — 服务器应用
// ---------------------------------------------------------------------------
ServerApp::ServerApp(int argc, char* argv[])
    : App(argc, argv)
{
    cxxopts::Options options("server", "game server");
    options.add_options()
        ("t,type", "process type (APP_TYPE enum: 1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat)", cxxopts::value<std::string>())
        ("r,resource",  "resource path", cxxopts::value<std::string>())
        ("i,instance", "instance id (1..100), port = port_bases[kind] + app_type * port_stride + id - 1", cxxopts::value<int>())
        ("g,group", "group id (1..100, default 1; game/gateway register etcd group key)", cxxopts::value<int>())
        ("w,weight", "machine weight (1..100, default 1; game only, larger gets more players)", cxxopts::value<int>())
        ("e,env",  "path to the .env file (default: <resource>/config/.env)", cxxopts::value<std::string>());

    try
    {
        auto result = options.parse(argc, argv);

        if (result.count("type"))
        {
            std::string typeStr   = result["type"].as<std::string>();
            int         typeValue = 0;
            const char* begin     = typeStr.data();
            const char* end       = begin + typeStr.size();
            auto [ptr, ec]        = std::from_chars(begin, end, typeValue);
            if (ec != std::errc() || ptr != end)
            {
                cli_error_ = "无效的 -t/--type 参数 \"" + typeStr + "\"（需要十进制 APP_TYPE 数值，如 1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat）";
            }
            else if (!AppTypeMgr::IsValidAppType(typeValue))
            {
                cli_error_ = "未知的 -t/--type 值 " + typeStr + "（应为 1.." +
                             std::to_string(APP_MAX) + "）";
            }
            else
            {
                appType_ = static_cast<APP_TYPE>(typeValue);
            }
        }
        else
        {
            cli_error_ = "缺少必需参数 -t/--type <APP_TYPE>（如 1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat）";
        }

        if (result.count("resource"))
        {
            std::string res_path = result["resource"].as<std::string>();
            ResPath::Instance()->SetResRootPath(res_path);
        }

        if (result.count("instance"))
        {
            const int id = result["instance"].as<int>();
            if (id < 1 || id > gb::config::kMaxInstanceId)
                cli_error_ = "无效的 -i/--instance 值 " + std::to_string(id) + "（应为 1.." +
                             std::to_string(gb::config::kMaxInstanceId) + "）";
            else
                gb::config::ConfigLoader::Instance()->SetInstanceId(id);
        }
        if (result.count("group"))
        {
            const int g = result["group"].as<int>();
            if (g < 1 || g > kMaxGroupId)
                cli_error_ = "无效的 -g/--group 值 " + std::to_string(g) + "（应为 1.." +
                             std::to_string(kMaxGroupId) + "）";
            else
                group_ = g;
        }
        if (result.count("weight"))
        {
            const int w = result["weight"].as<int>();
            if (w < 1 || w > kMaxWeight)
                cli_error_ = "无效的 -w/--weight 值 " + std::to_string(w) + "（应为 1.." +
                             std::to_string(kMaxWeight) + "）";
            else
                weight_ = w;
        }
        if (result.count("env"))
        {
            // 指定实例专属 .env；yml 路径仍由 -r 决定（"" 表示 Load 时自动推导）
            gb::config::ConfigLoader::Instance()->SetPaths("", result["env"].as<std::string>());
        }
    }
    catch (const std::exception& e)
    {
        cli_error_ = std::string("命令行参数解析失败: ") + e.what();
    }

    // Lua 入口缺省推导：server/<service>/main.lua（须在首次 GetConfig 前，即 App::Init 前）
    if (cli_error_.empty())
    {
        const std::string app_name = AppTypeMgr::Instance()->GetAppName(appType_);
        if (!app_name.empty())
            gb::lua_reload::SetServiceName(app_name);
    }
}

GbLogOptions ServerApp::BuildLogOptions()
{
    GbLogOptions opts;
    const std::string app_name = AppTypeMgr::Instance()->GetAppName(appType_);
    const std::string default_file = (app_name.empty() ? "server" : app_name) + ".log";
    const std::string yml_path = ResPath::Instance()->FindResPath("config/config.yml");

    std::string err;
    if (!gb::logcfg::LoadOptions(yml_path, default_file, opts, err))
    {
        log_cfg_error_ = err;
        GbLogOptions fallback;
        fallback.file_path = gb::logcfg::BuildLogFilePath("logs", "server", 1, gb::logcfg::MakeLogStamp());
        return fallback;
    }

    // 日志根目录：GB_LOG_ROOT > log.dir 为绝对路径 > 项目根/log.dir。
    // 项目根由 -r 指定的资源根推导（资源根即 <项目根>/res），不落到 resource/log4；
    // 相对路径一律相对项目根解析，和 Go 侧 resolveLogDir 保持一致（不依赖 cwd）。
    std::string res = ResPath::Instance()->FindResPath("");
    while (!res.empty() && (res.back() == '/' || res.back() == '\\'))
        res.pop_back();
    std::error_code ec;
    std::filesystem::path project_root;
    if (!res.empty())
    {
        std::filesystem::path res_abs = std::filesystem::absolute(res, ec);
        if (ec)
            res_abs = res;
        project_root = res_abs.parent_path();
    }
    else
    {
        // 没传 -r 且恰好在 resource 目录里启动时，退回当前目录作为基准。
        project_root = std::filesystem::current_path(ec);
        if (ec)
            project_root = ".";
    }

    std::string root = gb::logcfg::LogRootOverride();
    if (root.empty())
        root = opts.log_dir;
    const std::filesystem::path root_path(root);
    const std::filesystem::path resolved_root =
        root_path.is_absolute() ? root_path : (project_root / root_path);
    opts.file_path = gb::logcfg::BuildLogFilePath(
        resolved_root.string(), app_name, gb::config::ConfigLoader::Instance()->InstanceId(),
        gb::logcfg::MakeLogStamp());
    return opts;
}

int ServerApp::OnInit()
{
    if (!cli_error_.empty())
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", cli_error_);
        return -1;
    }
    if (!log_cfg_error_.empty())
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", log_cfg_error_);
        return -1;
    }

    // --- 配置校验：IP/端口非法直接启动失败，避免带着空地址进入运行期 ---
    std::pair<std::string, std::string> endpoint;
    std::string                         cfg_err;
    if (!AppTypeMgr::Instance()->TryGetServerIpPort(appType_, gb::config::EndpointKind::Tcp, endpoint, cfg_err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", cfg_err);
        return -1;
    }
    // 监听用 bind_ip（可通配 0.0.0.0），对外宣告地址由端点表 / advertise_ip 负责。
    const std::string& ip   = gb::config::ConfigLoader::Instance()->BindIp();
    const std::string& port = endpoint.second;

    // --- 配置引导：结构段 / 编号清单（含段位路由自校验）/ 黑名单（纯文件，失败即启动失败）---
    if (!BootstrapConfig())
        return -1;

    // --- MongoDB（可选）：配置了 mongodb.host 才建连；活动/玩法/存档数据直连 ---
    // 未配置（host 为空）时不建连，Lua 侧仍可自行 mongo.Connect；连接失败则启动失败。
    {
        std::string mongo_host;
        std::string mongo_err;
        if (gb::config::ConfigLoader::Instance()->GetString("mongodb.host", mongo_host, mongo_err,
                                                            false) &&
            !mongo_host.empty())
        {
            gb::MongoConfig mongo_cfg;
            if (!gb::LoadMongoConfig(mongo_cfg, mongo_err))
            {
                gb::log::Error(std::source_location::current(), "ServerApp: invalid mongodb config: {}", mongo_err);
                return -1;
            }
            if (!gb::MongoManager::Instance()->Init(mongo_cfg, mongo_err))
            {
                gb::log::Error(std::source_location::current(), "ServerApp: mongodb init failed: {}", mongo_err);
                return -1;
            }
        }
    }

    // --- 进程身份：线程池与 Worker 都按本服务名查自己的配置 ---
    const std::string service_name = AppTypeMgr::Instance()->GetAppName(appType_);

    // --- 抢占式线程池：只启动 thread_pool.<服务名> 配了线程数的进程 ---
    // 未配置 / 0 = 不启动（不创建任何线程）；未启用时也要登记指标，Prometheus 上能看到 0。
    const int tp_size = Runtime().ThreadPoolSizeOf(service_name);
    if (tp_size > 0)
        gb::ThreadPoolScheduler::Instance()->Init(static_cast<uint32_t>(tp_size));
    else
        gb::metrics::Metrics::Instance().ThreadPool().OnStarted(0);
    gb::log::Info(std::source_location::current(), "ServerApp: {} preemptive thread_pool size={} ({})", service_name, tp_size,
             tp_size > 0 ? "started" : "disabled");

    // --- worker — 按服务配置创建 N 个逻辑工作线程（子类通过 CreateWorkerLogic 注入）---
    int configured = Runtime().WorkerCountOf(service_name);
    if (configured < 1)
        configured = 1;
    if (configured > static_cast<int>(gb::kMaxShardWorkers))
        configured = static_cast<int>(gb::kMaxShardWorkers);
    worker_shard_count_ = static_cast<size_t>(configured);

    auto* work_mng = gb::WorkerManager::Instance();
    for (size_t shard = 0; shard < worker_shard_count_; ++shard)
    {
        auto logic = CreateWorkerLogic(shard, worker_shard_count_);
        if (!logic)
            logic = std::make_shared<DefaultWorkerLogic>();
        auto worker = work_mng->CreateWorker(std::move(logic), gb::SWT_Normal);
        // 注册到 Router（Worker 自身已携带 service_type，此处保持显式注册便于后续扩展）
        gb::NetworkManager::Instance()->GetRouter().RegisterWorker(gb::SWT_Normal, worker);
    }
    gb::log::Info(std::source_location::current(), "ServerApp: {} logic worker(s) created for {}", worker_shard_count_, service_name);

    // --- network — 启动网络 ---
    std::string uri = ip + ":" + port;

    gb::ServerOptions opts;
    opts.keep_alive_time    = -1;
    opts.io_service_pool_size = 2;
    server_ = std::make_unique<gb::Server>(opts);

    // 每来一个连接打一条 INFO 会在高频接入/健康探测时刷屏，降到 DEBUG（默认 info 级别不落盘）。
    server_->SetConnnectCallBack([](const gb::SessionPtr& session) {
        gb::log::Debug(std::source_location::current(), "Accept:{}", session->remote_endpoint().address().to_string());
    });
    server_->SetCloseCallBack([this](const gb::SessionPtr& session) {
        gb::log::Debug(std::source_location::current(), "Close:{}", session->remote_endpoint().address().to_string());
        OnSessionClosed(session);
    });

    gb::NetworkManager::Instance()->Init(server_.get());

    // 先启动 Server（Start 内同步创建 IO 池），子类 OnServerInit 才能取到
    // server_->GetIoServicePool() 的 io_context（HTTP 共享等）
    if (!server_->Start(uri))
    {
        gb::log::Error(std::source_location::current(), "ServerApp::OnInit server start failed: {}", uri);
        return -1;
    }

    // 注册进程级共享 IO 池（Redis/PG 中间件每次轮询获取其中的 io_context）
    gb::ProcessIoContext::Set(server_->GetIoServicePool());

    // --- 声明了 kcp 端点的服务（当前只有 scene）：额外起一个 KCP 监听 ---
    // KCP 会话与 TCP 会话共用 NetworkManager 的 Listen/Dispatch/Send，
    // 因此这里只需要再 Init 一次（把接收回调设到同一个 NetworkManager）。
    if (gb::config::ConfigLoader::Instance()->HasEndpointKind(
            appType_, gb::config::EndpointKind::Kcp))
    {
        std::pair<std::string, std::string> kcp_ep;
        std::string                        kcp_err;
        if (!AppTypeMgr::Instance()->TryGetServerIpPort(
                appType_, gb::config::EndpointKind::Kcp, kcp_ep, kcp_err))
        {
            gb::log::Error(std::source_location::current(), "ServerApp: {}", kcp_err);
            StopAdminAndServer();
            return -1;
        }
        const std::string kcp_uri = ip + ":" + kcp_ep.second;
        gb::ServerOptions kopts;
        kopts.keep_alive_time      = -1;
        kopts.io_service_pool_size = 2;
        kopts.transport_type       = gb::TRANSPORT_TYPE::KCP;
        kcp_server_ = std::make_unique<gb::Server>(kopts);
        kcp_server_->SetCloseCallBack([this](const gb::SessionPtr& session) {
            gb::log::Debug(std::source_location::current(), "Kcp Close:{}", session->remote_endpoint().address().to_string());
            OnSessionClosed(session);
        });
        gb::NetworkManager::Instance()->Init(kcp_server_.get());
        if (!kcp_server_->Start(kcp_uri))
        {
            gb::log::Error(std::source_location::current(), "ServerApp::OnInit kcp server start failed: {}", kcp_uri);
            StopAdminAndServer();
            return -1;
        }
        gb::log::Info(std::source_location::current(), "ServerApp: kcp endpoint listening on {} (advertise {})", kcp_uri,
                 kcp_ep.first + ":" + kcp_ep.second);
    }

    // --- 运维管理面（admin HTTP，仅本机监听，Bearer token 鉴权）---
    gb::ops::AdminEndpointConfig admin_cfg;
    std::string                   admin_err;
    const std::string             cfg_path = ResPath::Instance()->FindResPath("config/config.yml");
    if (!gb::ops::LoadAdminConfig(appType_, admin_cfg, admin_err))
    {
        gb::log::Error(std::source_location::current(), "ServerApp: {}", admin_err);
        StopAdminAndServer();
        return -1;
    }
    if (admin_cfg.enabled)
    {
        admin_server_ = std::make_unique<gb::AdminServer>();
        admin_server_->AddReadyCheck("server", [this]() -> std::pair<bool, std::string> {
            const bool up = server_started_.load();
            return {up, up ? "running" : "stopped"};
        });
        if (!admin_server_->Start(admin_cfg,
                                  AppTypeMgr::Instance()->GetAppName(appType_),
                                  static_cast<int>(appType_),
                                  GB_GIT_SHA,
                                  GB_BUILD_TIME,
                                  admin_err))
        {
            gb::log::Error(std::source_location::current(), "ServerApp: admin server start failed ({}:{}): {}",
                      admin_cfg.ip, admin_cfg.port, admin_err);
            StopAdminAndServer();
            return -1;
        }
        gb::log::Info(std::source_location::current(), "ServerApp: admin endpoint listening on {}:{}", admin_cfg.ip, admin_server_->Port());
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: admin endpoint disabled (no admin base port / instance for {} in {})",
                 AppTypeMgr::Instance()->GetAppName(appType_), cfg_path);
    }

    // --- 服务引导：NATS 统一连接 + etcd 结构化注册（外部依赖不可达只告警）---
    BootstrapServices();

    // 子类钩子（此时 IO 池已就绪）
    if (int ret = OnServerInit(); ret != 0)
    {
        gb::log::Error(std::source_location::current(), "ServerApp::OnInit OnServerInit failed (code={})", ret);
        StopAdminAndServer();
        return ret;
    }

    server_started_.store(true);
    return 0;
}

int ServerApp::OnStartup()
{
    auto* work_mng = gb::WorkerManager::Instance();
    for (auto& w : work_mng->GetWorkers())
    {
        if (!w)
            continue;
        // 每个 Worker 在自身线程执行 OnStartup：处理器注册按当前 Worker 槽位归位，
        // Lua 状态与分片状态只从所属线程访问。
        if (!w->InvokeSync([w]() { w->OnStartup(); }))
            gb::log::Error(std::source_location::current(), "ServerApp: worker[{}] OnStartup dispatch failed", w->GetIndex());
    }
    // 所有 shard 槽位登记完毕后再建立进程级 NATS 分片订阅，避免启动窗口丢消息。
    gb::NatsManager::Instance()->ActivateSharded();
    // Lua watcher：仅配置 <lua watch="true"/>（debug 默认开启）时启动；release 默认关闭，
    // 改脚本后由 GM 命令 POST /admin/lua/reload 手动触发生效
    gb::lua_reload::LuaReloadManager::Instance().StartWatcher();
    return 0;
}

void ServerApp::StopAdminAndServer()
{
    if (admin_server_)
    {
        admin_server_->Stop();
        admin_server_.reset();
    }
    if (server_)
        server_->Stop();
    if (kcp_server_)
        kcp_server_->Stop();
}

void ServerApp::StopRuntimeEndpoints()
{
    if (endpoints_stopped_.exchange(true, std::memory_order_acq_rel))
        return; // 已停过：OnStopNetwork / OnCleanup 可任意顺序、任意次数调用

    // 先停 Lua watcher（避免关闭过程中还在派发重载任务），再关管理面与业务网络
    gb::lua_reload::LuaReloadManager::Instance().StopWatcher();
    server_started_.store(false);
    if (admin_server_)
        admin_server_->Stop();

    // 阶段 1：先取消中间件在共享 IO 池上的异步连接/定时器等常驻工作，
    // 否则这些在途操作会阻止 IO 线程排干（直到超时强制停止，可能留下持锁线程）
    ::CloseRedisPool();
    ::ClosePgConnection();
    ::CloseMongo();
    // 阶段 2：停止监听/会话/网络 IO 线程
    if (server_)
        server_->Stop();
    if (kcp_server_)
        kcp_server_->Stop();
}

void ServerApp::ReleaseRuntimeResources()
{
    if (resources_released_.exchange(true, std::memory_order_acq_rel))
        return;

    admin_server_.reset();
    registry_.Stop();
    // 释放 NATS 订阅/处理器引用（此时各 Worker 已退出、Lua 状态仍存活）
    gb::NatsManager::Instance()->Disconnect();
    gb::ProcessIoContext::Clear();
}

void ServerApp::OnStopNetwork()
{
    StopRuntimeEndpoints();
}

int ServerApp::OnCleanup()
{
    // 与 OnStopNetwork 共用同一套幂等停止序列，不再各自抄一遍
    StopRuntimeEndpoints();
    ReleaseRuntimeResources();
    return 0;
}

int ServerApp::OnUnInit() { return 0; }
