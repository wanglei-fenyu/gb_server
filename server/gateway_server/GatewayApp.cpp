#include "GatewayApp.h"

#include "app/types.h"
#include "log/log.h"
#include "misc/config_loader.h"
#include "misc/runtime_config.h"
#include "worker/worker_manager.h"

#include <string>
#include <utility>

GatewayApp::GatewayApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

std::vector<gb::gateway::GameLink> GatewayApp::GroupGameLinks(int group) const
{
    std::vector<gb::gateway::GameLink> links;
    if (group < 0)
        return links;
    const auto it = Runtime().groups.find(group);
    if (it == Runtime().groups.end())
        return links;

    auto* loader = gb::config::ConfigLoader::Instance();
    for (int instance : it->second.game)
    {
        std::string ip;
        uint16_t    port{0};
        std::string err;
        if (!loader->GetEndpoint(static_cast<int>(APP_GAME),
                                 gb::config::EndpointKind::Tcp, instance, ip, port, err))
        {
            LOG_WARN("GatewayApp: game[{}] endpoint unavailable: {}", instance, err);
            continue;
        }
        gb::gateway::GameLink l;
        l.instance = instance;
        l.addr     = ip + ":" + std::to_string(port);
        links.push_back(std::move(l));
    }
    return links;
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
    return std::make_shared<GatewayWorkerLogic>(std::move(deps));
}

int GatewayApp::OnServerInit()
{
    const int instance = gb::config::ConfigLoader::Instance()->InstanceId();
    const int group    = Runtime().GroupOf(AppTypeMgr::Instance()->GetAppName(APP_GATEWAY),
                                            instance);
    if (group < 0)
        LOG_WARN("GatewayApp: gateway[{}] 未归属任何 group，专线表为空", instance);

    // 跨分片共享：路由规则只读；game 专线一个进程只建一份连接，回包按 uid 回到对应分片。
    router_ = std::make_shared<gb::gateway::ForwardRouter>(Catalog(), Runtime().routes);
    links_  = std::make_shared<gb::gateway::GameLinkManager>(group, GroupGameLinks(group));
    std::string link_err;
    if (!links_->Start(link_err))
        LOG_WARN("GatewayApp: game links not started: {}", link_err);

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
        state->handlers  = std::make_shared<gb::gateway::GatewayHandlers>(std::move(hd));
        return state;
    });

    const auto heartbeat = Heartbeat();
    LOG_INFO("GatewayApp: group={} instance={} shards={} game_links={} heartbeat={}s/{}miss/{}s",
             group, instance, shard_count, links_->Links().size(), heartbeat.interval_sec,
             heartbeat.miss, heartbeat.idle_timeout_sec);
    return 0;
}

int GatewayApp::OnCleanup()
{
    // 所有 Worker 线程已退出后再停专线，避免与分片线程发送回包并发。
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
        LOG_WARN("GatewayApp: post session-closed failed worker={}", worker_index);
}
