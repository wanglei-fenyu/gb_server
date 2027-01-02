module;
#include <source_location>
#include <atomic>
#include <utility>

#include <string>
#include <chrono>
#include <functional>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.assembly;
import gb.assembly.middleware;
import gb.assembly.script;
import gb.base.config;
import gb.base.handoff;
import gb.base.log;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.mongodb;
import gb.middleware.nats;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.redis;
import gb.runtime.router;
import gb.runtime.worker;
namespace gb::assembly
{

/// 把 gb_runtime 的 Worker / 路由 / 定时器适配为中间件注入点。
/// 中间件只依赖钩子接口，不再链接 gb_runtime；由装配层在启动时注入一次。
void InstallMiddlewareRuntimeHooks()
{
    static std::atomic<bool> installed{false};
    bool                     expected = false;
    if (!installed.compare_exchange_strong(expected, true))
        return;

    gb::NatsRuntimeHooks nh;
    nh.current_worker_index = []() -> size_t {
        return gb::WorkerManager::Instance()->CurrentWorkerIndex();
    };
    nh.normal_worker_count = []() -> size_t {
        return gb::WorkerManager::Instance()->NormalWorkerCount();
    };
    nh.post_to_worker = [](size_t index, std::function<void()> fn) -> bool {
        return gb::WorkerManager::Instance()->PostToWorker(index, std::move(fn));
    };
    nh.resolve_worker_index = [](uint32_t message_type, uint64_t user_unique_id) -> size_t {
        return gb::NetworkManager::Instance()->GetRouter().ResolveWorkerIndex(
            message_type, user_unique_id);
    };
    nh.register_timer = [](std::chrono::milliseconds timeout,
                           std::function<void()>                fn) -> int64_t {
        auto worker = gb::WorkerManager::Instance()->GetCurWorker();
        if (!worker)
            return -1;
        return worker->GetTimerManager()->RegisterTimer(timeout, std::move(fn), false);
    };
    nh.unregister_timer = [](int64_t timer_id) {
        if (timer_id < 0)
            return;
        auto worker = gb::WorkerManager::Instance()->GetCurWorker();
        if (worker)
            worker->GetTimerManager()->UnRegisterTimer(timer_id);
    };
    gb::SetNatsRuntimeHooks(std::move(nh));

    gb::EtcdRuntimeHooks eh;
    eh.current_poster = []() -> gb::EtcdPoster {
        auto worker = gb::WorkerManager::Instance()->GetCurWorker();
        if (!worker)
            return {};
        gb::WorkerExecutor executor(worker);
        return [executor](std::function<void()> fn) mutable {
            return executor.Dispatch(std::move(fn));
        };
    };
    eh.main_poster = []() -> gb::EtcdPoster {
        gb::WorkerExecutor executor = gb::WorkerExecutor::Main(true);
        return [executor](std::function<void()> fn) mutable {
            return executor.Dispatch(std::move(fn));
        };
    };
    gb::SetEtcdRuntimeHooks(std::move(eh));

    // 中间件协程（Redis / PG / MongoDB 的 Co* 接口）恢复回投：
    // 完成回调在中间件 IO 线程触发，经 poster 回到发起协程的 Worker 线程再 resume。
    // inline_fallback=false：投递失败由 ResumeCoroutine 打 Error 日志后内联降级，不静默在错误线程执行。
    gb::CoroRuntimeHooks ch;
    ch.current_poster = []() -> gb::CoroResumePoster {
        auto worker = gb::WorkerManager::Instance()->GetCurWorker();
        if (!worker)
            return {};
        gb::WorkerExecutor executor(worker, /*inline_fallback=*/false);
        return [executor](std::function<void()> fn) mutable {
            return executor.Dispatch(std::move(fn));
        };
    };
    gb::SetCoroRuntimeHooks(std::move(ch));

    // Worker 过载恢复：恢复被背压暂停的连接（原先 worker_manager 直接调用 NetworkManager）
    gb::SetWorkerRecoveredHook([]() {
        gb::NetworkManager::Instance()->ResumeBackpressuredSessions();
    });

    // Lua 绑定注册表：Worker 初始化 Lua 时调用（原 worker.cpp 直接调用 _lua_）
    gb::SetLuaBindingsRegistrar(&::RegisterLuaBindings);
}

DefaultServerAssembly::DefaultServerAssembly()
{
    InstallMiddlewareRuntimeHooks();
}

bool DefaultServerAssembly::OnPreInit(ServerApp& /*app*/, std::string& err)
{
    InstallMiddlewareRuntimeHooks();

    // MongoDB（可选）：配置了 mongodb.host 才建连；未配置（host 为空）时不建连，
    // Lua 侧仍可自行 mongo.Connect；连接失败则启动失败。
    std::string mongo_host;
    std::string mongo_err;
    if (gb::config::ConfigLoader::Instance()->GetString("mongodb.host", mongo_host, mongo_err, false) &&
        !mongo_host.empty())
    {
        gb::MongoConfig mongo_cfg;
        if (!gb::LoadMongoConfig(mongo_cfg, mongo_err))
        {
            err = "invalid mongodb config: " + mongo_err;
            return false;
        }
        if (!gb::MongoManager::Instance()->Init(mongo_cfg, mongo_err))
        {
            err = "mongodb init failed: " + mongo_err;
            return false;
        }
    }
    return true;
}

void DefaultServerAssembly::OnServicesReady(ServerApp& app)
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
    // Redis：所有 C++ 服务统一初始化进程级连接池（C++/Lua 直连读写；db 的会话/路由复用同一池）。
    // 配置非法时不阻断启动：RedisRuntime 保持未初始化，GetConnection() 返回 nullptr；
    // 强依赖 Redis 的 db 会在自己的 OnServerInit 中检查并启动失败。
    {
        std::string redis_err;
        if (!gb::RedisRuntime::Instance().InitFromConfig(redis_err))
            gb::log::Warn(std::source_location::current(), "ServerApp: Redis 直连不可用（{}）", redis_err);
        else
            gb::log::Info(std::source_location::current(), "ServerApp: Redis 直连连接池已启动（进程级，C++/Lua 共用）");
    }

    std::string etcd_url;
    if (!loader->GetString("etcd.url", etcd_url, err, false) || etcd_url.empty())
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: etcd.url 未配置，跳过服务注册");
        return;
    }
    gb::ServiceRegistry::Options opts;
    opts.etcd_url = etcd_url;
    opts.ttl_sec  = 10;
    opts.cluster  = gb::config::ClusterName();
    if (!registry_.Start(opts, err))
    {
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
        return;
    }

    const APP_TYPE app_type = app.GetAppType();
    gb::ServiceInstance inst;
    inst.service  = AppTypeMgr::Instance()->GetAppName(app_type);
    inst.app_type = app_type;
    inst.instance = loader->InstanceId();
    // 分组与权重由启动参数声明：只有 game / gateway 参与分组；权重只有 game 生效。
    const bool grouped = (app_type == APP_GAME || app_type == APP_GATEWAY);
    inst.group = grouped ? app.Group() : -1;

    // 每个服务按 service_types.kinds 填齐自己的地址字段（统一为 host:port，
    // 与 Go 侧一致）；没有该类端点就留空串，不写假地址。
    auto fill_addr = [&](gb::config::EndpointKind kind, std::string& out) {
        // 未在 service_types.kinds 声明的端点直接留空（如 game 无 http），
        // 不做可选探测以免把「未声明」误报成配置错误日志。
        if (!loader->HasEndpointKind(static_cast<int>(app_type), kind))
            return;
        std::pair<std::string, std::string> ep;
        std::string ep_err;
        if (AppTypeMgr::Instance()->TryGetServerIpPort(app_type, kind, ep, ep_err))
            out = ep.first + ":" + ep.second;
    };
    fill_addr(gb::config::EndpointKind::Tcp, inst.tcp_addr);
    fill_addr(gb::config::EndpointKind::Kcp, inst.kcp_addr);
    fill_addr(gb::config::EndpointKind::Http, inst.http_addr);
    fill_addr(gb::config::EndpointKind::Admin, inst.admin_addr);
    // capacity 只对 game 有意义（玩家容量选址），其它服务保持 0，避免把
    // capacity_per_game 撒到 db / scene / gateway 上造成语义不一致。
    if (app_type == APP_GAME)
    {
        inst.capacity = app.Runtime().player_route.capacity_per_game;
        inst.weight   = app.Weight();
    }
    if (!registry_.Register(inst, err))
        gb::log::Warn(std::source_location::current(), "ServerApp: {}", err);
    else
        gb::log::Info(std::source_location::current(), "ServerApp: etcd registered {}[{}] group={} weight={} tcp={} kcp={} http={} admin={}",
                 inst.service, inst.instance, inst.group, inst.weight,
                 inst.tcp_addr, inst.kcp_addr, inst.http_addr, inst.admin_addr);
}

void DefaultServerAssembly::OnWorkersStarted(ServerApp& /*app*/)
{
    // 所有 shard 槽位登记完毕后再建立进程级 NATS 分片订阅，避免启动窗口丢消息。
    gb::NatsManager::Instance()->ActivateSharded();
}

void DefaultServerAssembly::OnStopEndpoints(ServerApp& /*app*/)
{
    // 阶段 1：先取消中间件在共享 IO 池上的异步连接/定时器等常驻工作，
    // 否则这些在途操作会阻止 IO 线程排干（直到超时强制停止，可能留下持锁线程）
    // RedisRuntime::Close() 只静默（断开连接、取消重连）并保留池/连接对象，
    // 等 Worker 与 NATS 排空后在 OnRelease 里 Release()；业务组件持有的原始
    // RedisConnectionPool*/RedisConnection* 在阶段 1~3 期间仍然有效。
    gb::RedisRuntime::Instance().Close();
    ::CloseRedisPool();
    ::ClosePgConnection();
    ::CloseMongo();
}

void DefaultServerAssembly::OnRelease(ServerApp& /*app*/)
{
    registry_.Stop();
    // 释放 NATS 订阅/处理器引用（此时各 Worker 已退出、Lua 状态仍存活）
    gb::NatsManager::Instance()->Disconnect();
    // 阶段 4：Worker/NATS 已排空、IO 线程已停止，释放阶段 1 保留的 Redis 池与连接对象。
    gb::RedisRuntime::Instance().Release();
}

} // namespace gb::assembly
