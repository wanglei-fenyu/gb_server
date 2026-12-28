#include "SceneApp.h"

#include "SceneWorkerLogic.h"

#include "app/types.h"
#include "log/log.h"
#include "misc/config_loader.h"
#include "misc/runtime_config.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "network/router/router.h"
#include "slice_worker_table.h"

#include <utility>

SceneApp::SceneApp(int argc, char* argv[])
    : ServerApp(argc, argv)
{
}

int SceneApp::OnInit()
{
    // 必须在 ServerApp::OnInit() 创建/注册 Worker 之前设置策略
    auto& router = gb::NetworkManager::Instance()->GetRouter();
    router.SetPolicy(gb::Router::Policy::Stateful);
    router.AllowUnboundTypes({static_cast<uint32_t>(gb::MT_Scene_ClientMsg)});
    LOG_INFO("SceneApp: router policy=Stateful (player_id -> slice owner worker via entity route), "
             "first-enter fallback type={}",
             static_cast<uint32_t>(gb::MT_Scene_ClientMsg));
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
    LOG_INFO("SceneApp: shards={} slice_worker_table=global (one worker may host multiple slices)",
             shard_count);
    return 0;
}
