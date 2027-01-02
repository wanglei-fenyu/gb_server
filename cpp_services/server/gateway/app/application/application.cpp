module;
#include <source_location>
#include <memory>
#include <string>
#include <utility>

#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <mutex>
#include <vector>
#include <functional>
module gb.server.gateway.app;
import gb.assembly;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
GatewayApp::GatewayApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
    // 显式装配中间件连接/注册/释放（实现位于 gb_assembly）：
    // ServerApp 本身不再隐式依赖任何 middleware。
    SetAssembly(std::make_unique<gb::assembly::DefaultServerAssembly>());
}

gb::gateway::HeartbeatPolicy GatewayApp::Heartbeat() const
{
    gb::gateway::HeartbeatPolicy p;
    p.interval_sec    = Runtime().heartbeat.client_interval_sec;
    p.miss            = Runtime().heartbeat.miss;
    p.idle_timeout_sec = Runtime().heartbeat.idle_timeout_sec;
    return p;
}

std::shared_ptr<gb::IWorkerLogic> GatewayApp::CreateWorkerLogic(size_t shard_index,
                                                                size_t /*shard_count*/)
{
    // OnServerInit() 会按 worker 数构建 shards_；WorkerLogic 在 OnStartup 时再取自己那片。
    GatewayWorkerLogic::Deps deps;
    deps.shards      = &shards_;
    deps.shard_index = shard_index;
    deps.heartbeat   = Heartbeat();
    deps.discovery   = &discovery_;
    deps.db_discovery = &db_discovery_;
    return std::make_shared<GatewayWorkerLogic>(std::move(deps));
}

int GatewayApp::OnServerInit()
{
    const int instance = gb::config::ConfigLoader::Instance()->InstanceId();
    const int group    = Group();

    // 跨分片共享：路由规则只读；game 专线一个进程只建一份连接，回包按 uid 回到对应分片。
    // 链路表由 etcd 服务发现维护（GameDiscovery 在 shard 0 OnStartup 启动并 watch）。
    router_    = std::make_shared<gb::gateway::ForwardRouter>(Catalog(), Runtime().app_type_by_name);
    links_     = std::make_shared<gb::gateway::GameLinkManager>(group);
    links_->Start();
    discovery_ = std::make_shared<gb::gateway::GameDiscovery>(group, links_);
    db_discovery_ = std::make_shared<gb::gateway::DbDiscovery>();

    directory_ = std::make_shared<gb::gateway::SessionDirectory>();

    const size_t shard_count = WorkerShardCount();
    shards_.Build(shard_count, [&](size_t shard, size_t /*count*/) {
        auto state     = std::make_shared<gb::gateway::GatewayShard>();
        state->sessions = std::make_shared<gb::gateway::SessionTable>();
        state->pending  = std::make_shared<gb::gateway::PendingReplyTable>();

        gb::gateway::GatewayHandlers::Deps hd;
        hd.sessions      = state->sessions;
        hd.pending       = state->pending;
        hd.router        = router_;
        hd.links         = links_;
        hd.catalog       = Catalog();
        hd.heartbeat     = Heartbeat();
        hd.group         = group;
        hd.gate_instance = instance;
        hd.shard_index   = shard;
        hd.directory     = directory_;
        hd.db_discovery  = db_discovery_;
        state->handlers  = std::make_shared<gb::gateway::GatewayHandlers>(std::move(hd));
        return state;
    });

    const auto heartbeat = Heartbeat();
    gb::log::Info(std::source_location::current(),
             "GatewayApp: group={} instance={} shards={} game_discovery={} db_discovery={} heartbeat={}s/{}miss/{}s",
             group, instance, shard_count, discovery_->Prefix(), db_discovery_->Prefix(),
             heartbeat.interval_sec, heartbeat.miss, heartbeat.idle_timeout_sec);
    return 0;
}

int GatewayApp::OnCleanup()
{
    // 所有 Worker 线程已退出后再取消发现 watch、停专线，避免与分片线程并发。
    if (discovery_)
        discovery_->Stop();
    if (db_discovery_)
        db_discovery_->Stop();
    if (links_)
        links_->Stop();
    return ServerApp::OnCleanup();
}

void GatewayApp::OnSessionClosed(const gb::SessionPtr& session)
{
    // IO 线程回调：只查会话索引，把清理与离线通知投递回会话所属分片 Worker。
    if (!directory_ || !session)
        return;
    uint64_t player_id    = 0;
    size_t   worker_index = 0;
    if (!directory_->TakeBySession(session.get(), player_id, worker_index))
        return;
    (void)player_id;
    auto worker = gb::WorkerManager::Instance()->GetWorker(worker_index);
    auto shard  = shards_.AtWorkerIndex(worker_index);
    if (!worker || !shard || !shard->handlers)
        return;
    const bool posted = worker->Post([shard, session]() {
        shard->handlers->OnSessionClosed(session);
    });
    if (!posted)
        gb::log::Warn(std::source_location::current(), "GatewayApp: post session-closed failed worker={}", worker_index);
}
