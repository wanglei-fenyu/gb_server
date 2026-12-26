#include "GatewayApp.h"

#include "app/types.h"
#include "log/log.h"
#include "misc/config_loader.h"
#include "misc/runtime_config.h"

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

std::shared_ptr<gb::IWorkerLogic> GatewayApp::CreateWorkerLogic()
{
    GatewayWorkerLogic::Deps deps;
    deps.handlers  = &handlers_;
    deps.links     = &links_;
    deps.sessions  = &sessions_;
    deps.pending   = &pending_;
    deps.heartbeat = Heartbeat();
    return std::make_shared<GatewayWorkerLogic>(std::move(deps));
}

int GatewayApp::OnServerInit()
{
    const int instance = gb::config::ConfigLoader::Instance()->InstanceId();
    const int group    = Runtime().GroupOf(AppTypeMgr::Instance()->GetAppName(APP_GATEWAY),
                                            instance);
    if (group < 0)
        LOG_WARN("GatewayApp: gateway[{}] 未归属任何 group，专线表为空", instance);

    sessions_ = std::make_shared<gb::gateway::SessionTable>();
    pending_  = std::make_shared<gb::gateway::PendingReplyTable>();
    router_   = std::make_shared<gb::gateway::ForwardRouter>(Catalog(), Runtime().routes);
    links_    = std::make_shared<gb::gateway::GameLinkManager>(group, GroupGameLinks(group));

    gb::gateway::GatewayHandlers::Deps hd;
    hd.sessions  = sessions_;
    hd.pending   = pending_;
    hd.router    = router_;
    hd.links     = links_;
    hd.catalog   = Catalog();
    hd.heartbeat = Heartbeat();
    hd.group     = group;
    handlers_    = std::make_shared<gb::gateway::GatewayHandlers>(std::move(hd));

    LOG_INFO("GatewayApp: group={} instance={} game_links={} heartbeat={}s/{}miss/{}s",
             group, instance, links_->Links().size(), hd.heartbeat.interval_sec,
             hd.heartbeat.miss, hd.heartbeat.idle_timeout_sec);
    return 0;
}
