#include "gb_base_prelude.h"
import gb.middleware.etcd;

#pragma once
// ============================================================================
// server/db_server/DbWorkerLogic.h — db 服务的逻辑 Worker（只做生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 RouteTable
// 与 DbNatsHandlers；共享的 AuthService/RouteStore/PlayerPicker 由 App 注入。
// ============================================================================
#include "db_shard.h"
#include "worker/sharding.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class DbWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::db::DbShard>* shards{nullptr};
        size_t                               shard_index{0};
        /// App 成员 service_directory_ 的地址；仅 shard 0 在 OnStartup 启动发现。
        const std::shared_ptr<gb::ServiceDirectory>* discovery{nullptr};
    };

    explicit DbWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                               deps_;
    std::shared_ptr<gb::db::DbShard>   shard_;
};
