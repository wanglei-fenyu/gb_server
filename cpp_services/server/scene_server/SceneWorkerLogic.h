#include "gb_base_prelude.h"
import gb.base.metrics;

#pragma once
// ============================================================================
// server/scene_server/SceneWorkerLogic.h — scene 的逻辑 Worker（生命周期编排）
//
// 每个 shard 对应一个 Worker，持有自己那片的 SceneShard 与 SceneHandlers；
// 场景片由 SliceWorkerTable 全局映射表绑定到 Worker，同片玩家通过实体路由表绑到该 Worker。
// ============================================================================
#include "scene_handlers.h"
#include "scene_shard.h"
#include "worker/sharding.h"
#include "worker/worker_logic_interface.h"

#include <memory>
#include <string>

class SceneWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 分片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::scene::SceneShard>* shards{nullptr};
        size_t                                     shard_index{0};
        size_t                                     shard_count{1};
        int                                        group{0};
        /// 本实例号与 KCP 直连地址：随 player_scene 写进 Redis，供 scene.get 查询
        int                                        instance{0};
        std::string                                kcp_addr;
    };

    explicit SceneWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                                        deps_;
    std::shared_ptr<gb::scene::SceneShard>      shard_;
    std::shared_ptr<gb::scene::SceneHandlers>   handlers_;
    std::string                                 worker_label_;
    gb::metrics::SceneMetrics                   metrics_;
};
