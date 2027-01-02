module;
#include <source_location>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <functional>
module gb.server.game.app;
import gb.assembly;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.mongodb;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
GameApp::GameApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
    // 显式装配中间件连接/注册/释放（实现位于 gb_assembly）：
    // ServerApp 本身不再隐式依赖任何 middleware。
    SetAssembly(std::make_unique<gb::assembly::DefaultServerAssembly>());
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
    deps.discovery             = &gate_directory_;
    deps.scenes                = &scene_directory_;
    deps.db_directory          = &db_directory_;
    deps.resolver              = &slice_resolver_;
    deps.report_interval_sec   = Runtime().player_route.load_report_interval_sec;
    return std::make_shared<GameWorkerLogic>(std::move(deps));
}

int GameApp::OnServerInit()
{
    const int  instance = gb::config::ConfigLoader::Instance()->InstanceId();
    const int  group    = Group();
    const int  weight   = Weight();

    const std::string game_subject = gb::config::RuntimeConfig::GameSubject(group, instance);
    // 同组 gateway 走 etcd 发现：shard 0 在 OnStartup 建立 watch，登录时实时读快照。
    const std::string cluster = gb::config::ClusterName();
    gate_directory_ = std::make_shared<gb::ServiceDirectory>(
        gb::GroupServicePrefix(cluster, group, "gateway"));
    // 在线 scene 实例（含 kcp_addr）走 etcd 服务发现；片归属每次进场景经 db 查 Redis
    // <cluster>:slices（无本地快照、无 pub/sub），拿到权威归属后把 KCP 直连地址回给客户端。
    scene_directory_ = std::make_shared<gb::ServiceDirectory>(gb::ServicePrefix(cluster, "scene"));
    // 在线 db 实例目录：route.set 按玩家所属 owner 定向发给单个 db 实例（shard 0 驱动 watch）。
    db_directory_    = std::make_shared<gb::ServiceDirectory>(gb::ServicePrefix(cluster, "db"));
    slice_resolver_  = std::make_shared<gb::game::NatsSliceResolver>();
    auto gate_directory = std::make_shared<gb::game::EtcdGatewayDirectory>(group, gate_directory_);
    const size_t shard_count = WorkerShardCount();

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
        deps.reporter      = std::make_shared<gb::game::NatsRouteReporter>(game_subject, db_directory_);
        deps.gates         = gate_directory;
        deps.group         = group;
        deps.game_instance = instance;
        state->login_service = std::make_shared<gb::game::GameLoginService>(std::move(deps));

        // ---- IO 适配层 ----
        gb::game::GameNatsHandlers::Deps nd;
        nd.login    = state->login_service;
        nd.group    = group;
        nd.instance = instance;
        state->nats_handlers = std::make_shared<gb::game::GameNatsHandlers>(std::move(nd));

        gb::game::GameTcpHandlers::Deps td;
        td.players     = state->players;
        td.catalog     = Catalog();
        td.resolver    = slice_resolver_;
        td.scenes      = scene_directory_;
        td.player_data = std::make_shared<gb::game::MongoPlayerDataStore>();
        td.group       = group;
        td.instance    = instance;
        state->tcp_handlers = std::make_shared<gb::game::GameTcpHandlers>(std::move(td));
        return state;
    });

    // 玩家业务数据：集合/索引不存在则创建（player_id 唯一索引）。Mongo 未配置时
    // 服务仍可启动，数据请求会返回明确错误；配置后启动时失败只告警不阻塞其他玩法。
    if (gb::MongoManager::Instance()->IsInitialized())
    {
        std::string err;
        if (!gb::game::EnsurePlayerDataSchema(err))
            gb::log::Error(std::source_location::current(), "GameApp: ensure player_data schema failed: {}", err);
        else
            gb::log::Info(std::source_location::current(), "GameApp: player_data schema ready (db={} coll={} index=player_id)",
                     gb::game::PlayerDataDb(), gb::game::kPlayerDataCollection);
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "GameApp: mongodb not initialized; player_data requests will return error");
    }

    // ---- 周期负载上报（etcd，供 db 的 route.pick 挑最闲 game）----
    // 汇总全部分片玩家数：各分片 PlayerTable::Size() 为原子计数，可跨线程安全读取。
    load_reporter_ = std::make_shared<gb::game::EtcdLoadReporter>(
        static_cast<gb::ServiceRegistry*>(Registry()),
        [this]() -> std::size_t {
            std::size_t total = 0;
            shards_.ForEach([&](const std::shared_ptr<gb::game::GameShard>& shard) {
                if (shard && shard->players)
                    total += shard->players->Size();
            });
            return total;
        },
        Runtime().player_route.capacity_per_game);

    gb::log::Info(std::source_location::current(), "GameApp: group={} weight={} instance={} shards={} subject={} gate_dir={} db_dir={} capacity={}",
             group, weight, instance, shard_count, game_subject, gate_directory_->Prefix(),
             db_directory_->Prefix(),
             Runtime().player_route.capacity_per_game);
    return 0;
}

int GameApp::OnCleanup()
{
    // 所有 Worker 线程已退出后再取消发现 watch，避免与分片线程并发。
    if (gate_directory_)
        gate_directory_->Stop();
    if (scene_directory_)
        scene_directory_->Stop();
    if (db_directory_)
        db_directory_->Stop();
    return ServerApp::OnCleanup();
}
