#pragma once
// ============================================================================
// server/game_server/GameWorkerLogic.h — game 的逻辑 Worker（只做生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 GameShard；
// 玩家登录请求与 TCP 消息按 player_id 落到同一分片。负载上报只由 shard 0
// 的 Worker 周期执行（汇总全部分片玩家数）。
// ============================================================================
#include "game_nats_client.h"
#include "game_shard.h"
#include "middleware/etcd/service_directory.h"
#include "middleware/etcd/slice_catalog.h"
#include "worker/sharding.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class GameWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::game::GameShard>*        shards{nullptr};
        size_t                                          shard_index{0};
        const std::shared_ptr<gb::game::EtcdLoadReporter>* load{nullptr};
        /// App 成员 gate_directory_ 的地址；仅 shard 0 在 OnStartup 启动发现。
        const std::shared_ptr<gb::ServiceDirectory>*      discovery{nullptr};
        /// 在线 scene 实例目录与片归属目录（shard 0 启动 watch，跨分片只读快照）。
        const std::shared_ptr<gb::ServiceDirectory>*      scenes{nullptr};
        const std::shared_ptr<gb::SliceCatalog>*           slices{nullptr};
        int                                                report_interval_sec{5};
    };

    explicit GameWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                                 deps_;
    std::shared_ptr<gb::game::GameShard> shard_;
    float                                since_report_{0.0f};
};
