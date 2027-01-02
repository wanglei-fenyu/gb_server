// ============================================================================
// gb.server.game.app : worker_logic — GameWorkerLogic 分片逻辑
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <utility>
class PlayerLoginResp;
class ClientMessage;
class PlayerOfflineNotify;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.game.app : worker_logic;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
import :types;
import :nats_handlers;
import :adapters;
import :tcp_handlers;
import :shard;
export {
// ============================================================================
// server/game/app/worker_logic/worker_logic.cppm — game 的逻辑 Worker（只做生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 GameShard；
// 玩家登录请求与 TCP 消息按 player_id 落到同一分片。负载上报只由 shard 0
// 的 Worker 周期执行（汇总全部分片玩家数）。
// ============================================================================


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
        /// 在线 scene 实例目录（shard 0 启动 watch，跨分片只读快照）与片归属解析器
        const std::shared_ptr<gb::ServiceDirectory>*      scenes{nullptr};
        /// 在线 db 实例目录（route.set 按玩家 owner 定向；shard 0 启动 watch，跨分片只读快照）
        const std::shared_ptr<gb::ServiceDirectory>*      db_directory{nullptr};
        const std::shared_ptr<gb::game::ISliceResolver>*  resolver{nullptr};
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
} // export
