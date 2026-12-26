#include "GameApp.h"

#include "game_protocol.h"

#include "app/types.h"
#include "log/log.h"
#include "misc/config_loader.h"
#include "misc/runtime_config.h"

#include <string>
#include <utility>
#include <vector>

GameApp::GameApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

std::vector<std::string> GameApp::GroupGatewayAddrs(int group) const
{
    std::vector<std::string> addrs;
    if (group < 0)
        return addrs;
    const auto it = Runtime().groups.find(group);
    if (it == Runtime().groups.end())
        return addrs;

    auto* loader = gb::config::ConfigLoader::Instance();
    for (int instance : it->second.gateway)
    {
        std::string ip;
        uint16_t    port{0};
        std::string err;
        if (!loader->GetEndpoint(static_cast<int>(APP_GATEWAY),
                                 gb::config::EndpointKind::Tcp, instance, ip, port, err))
        {
            LOG_WARN("GameApp: gateway[{}] endpoint unavailable: {}", instance, err);
            continue;
        }
        addrs.push_back(ip + ":" + std::to_string(port));
    }
    return addrs;
}

std::shared_ptr<gb::IWorkerLogic> GameApp::CreateWorkerLogic(size_t shard_index,
                                                             size_t /*shard_count*/)
{
    // 此时 OnInit 已完成 BootstrapConfig()，但 OnServerInit() 尚未执行：
    // shards_ 在 OnServerInit() 构建，WorkerLogic 在 OnStartup() 时再取自己那片。
    GameWorkerLogic::Deps deps;
    deps.shards                = &shards_;
    deps.shard_index           = shard_index;
    deps.load                  = &load_reporter_;
    deps.report_interval_sec   = Runtime().player_route.load_report_interval_sec;
    return std::make_shared<GameWorkerLogic>(std::move(deps));
}

int GameApp::OnServerInit()
{
    const int  instance = gb::config::ConfigLoader::Instance()->InstanceId();
    const auto service  = AppTypeMgr::Instance()->GetAppName(APP_GAME);
    const int  group    = Runtime().GroupOf(service, instance);
    if (group < 0)
    {
        LOG_WARN("GameApp: game[{}] 未归属任何 group，登录后无法选择 gate", instance);
    }

    const std::string game_subject = gb::config::RuntimeConfig::GameSubject(group, instance);
    const auto        gate_addrs   = GroupGatewayAddrs(group);
    const size_t      shard_count  = WorkerShardCount();

    shards_.Build(shard_count, [&](size_t /*shard*/, size_t /*count*/) {
        auto state = std::make_shared<gb::game::GameShard>();
        // ---- 纯状态模块 ----
        state->players  = std::make_shared<gb::game::PlayerTable>();
        state->selector = std::make_shared<gb::game::GateSelector>();

        // ---- 业务编排（外部能力全部通过接口注入）----
        gb::game::LoginServiceDeps deps;
        deps.players       = state->players;
        deps.selector      = state->selector;
        deps.loader        = std::make_shared<gb::game::NatsPlayerLoader>();
        deps.reporter      = std::make_shared<gb::game::NatsRouteReporter>(game_subject);
        deps.group         = group;
        deps.game_instance = instance;
        deps.gate_addrs    = gate_addrs;
        state->login_service = std::make_shared<gb::game::GameLoginService>(std::move(deps));

        // ---- IO 适配层 ----
        gb::game::GameNatsHandlers::Deps nd;
        nd.login    = state->login_service;
        nd.group    = group;
        nd.instance = instance;
        state->nats_handlers = std::make_shared<gb::game::GameNatsHandlers>(std::move(nd));

        gb::game::GameTcpHandlers::Deps td;
        td.players  = state->players;
        td.catalog  = Catalog();
        td.group    = group;
        td.instance = instance;
        state->tcp_handlers = std::make_shared<gb::game::GameTcpHandlers>(std::move(td));
        return state;
    });

    // ---- 周期负载上报（etcd，供 db 的 route.pick 挑最闲 game）----
    // 汇总全部分片玩家数：各分片 PlayerTable::Size() 为原子计数，可跨线程安全读取。
    load_reporter_ = std::make_shared<gb::game::EtcdLoadReporter>(
        Registry(),
        [this]() -> std::size_t {
            std::size_t total = 0;
            shards_.ForEach([&](const std::shared_ptr<gb::game::GameShard>& shard) {
                if (shard && shard->players)
                    total += shard->players->Size();
            });
            return total;
        },
        Runtime().player_route.capacity_per_game);

    LOG_INFO("GameApp: group={} instance={} shards={} subject={} gates={} capacity={}",
             group, instance, shard_count, game_subject, gate_addrs.size(),
             Runtime().player_route.capacity_per_game);
    return 0;
}
