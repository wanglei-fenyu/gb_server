module;
#include <source_location>
#include <memory>
#include <utility>

#include <string>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <vector>
module gb.server.scene.app;
import gb.assembly;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.router;
import gb.runtime.worker;
import gb.server.scene.core;
SceneApp::SceneApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
    // 显式装配中间件连接/注册/释放（实现位于 gb_assembly）：
    // ServerApp 本身不再隐式依赖任何 middleware。
    SetAssembly(std::make_unique<gb::assembly::DefaultServerAssembly>());
}

int SceneApp::OnInit()
{
    // 必须在 ServerApp::OnInit() 创建/注册 Worker 之前设置策略
    auto& router = gb::NetworkManager::Instance()->GetRouter();
    router.SetPolicy(gb::Router::Policy::Stateful);
    // 首次进入与跨实例切图请求都还没绑定实体路由：登记为允许未绑定入口，
    // 由 Router 按 uid hash 兜底落片，处理器再查 SliceWorkerTable 转到片 Owner Worker。
    router.AllowUnboundTypes({static_cast<uint32_t>(gb::MT_Scene_ClientMsg),
                              static_cast<uint32_t>(gb::MT_Scene_Switch)});
    gb::log::Info(std::source_location::current(), "SceneApp: router policy=Stateful (player_id -> slice owner worker via entity route), "
             "unbound fallback types={},{}",
             static_cast<uint32_t>(gb::MT_Scene_ClientMsg),
             static_cast<uint32_t>(gb::MT_Scene_Switch));
    return ServerApp::OnInit();
}

std::shared_ptr<gb::IWorkerLogic> SceneApp::CreateWorkerLogic(size_t shard_index,
                                                              size_t shard_count)
{
    SceneWorkerLogic::Deps deps;
    deps.shards      = &shards_;
    deps.shard_index = shard_index;
    deps.shard_count = shard_count;
    // scene 不参与分组（-g/-w 只对 game / gateway 有意义）：-1 表示未分组，
    // 离线通知退化为通配订阅（见 nats_subject.h）。
    deps.group       = -1;
    deps.instance    = gb::config::ConfigLoader::Instance()->InstanceId();
    std::pair<std::string, std::string> kcp_ep;
    std::string                         kcp_err;
    if (AppTypeMgr::Instance()->TryGetServerIpPort(
            appType_, gb::config::EndpointKind::Kcp, kcp_ep, kcp_err))
    {
        deps.kcp_addr = kcp_ep.first + ":" + kcp_ep.second;
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "SceneApp: kcp endpoint unresolved: {}", kcp_err);
    }
    return std::make_shared<SceneWorkerLogic>(std::move(deps));
}

int SceneApp::OnServerInit()
{
    const size_t shard_count = WorkerShardCount();
    shards_.Build(shard_count, [](size_t shard, size_t count) {
        return std::make_shared<gb::scene::SceneShard>(shard, count);
    });
    // 片 → Worker 的进程内全局映射表：首次进入按 slice_id 确定性登记，之后一律查表。
    gb::SliceWorkerTable::Instance().Init(shard_count);
    gb::log::Info(std::source_location::current(), "SceneApp: shards={} slice_worker_table=global (one worker may host multiple slices)",
             shard_count);
    return 0;
}
