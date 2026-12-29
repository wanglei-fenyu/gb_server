#include "gb_base_prelude.h"
import gb.runtime.app;
import gb.runtime.worker;

#pragma once
// ============================================================================
// server/game_server/GameApp.h — game 服务进程
//
// 只负责「组装」：读配置 → 构造各分片模块与进程级负载上报 → 注入逻辑 Worker。
// 不含业务规则，规则在 game_login_service / game_state / game_*_handlers。
//
// 一次登录的模块链路（按 player_id % N 落到同一分片）：
//   login(Go) --NATS gb.game.<g>.<i>.player.login--> 分片 GameNatsHandlers
//      -> GameLoginService
//         -> NatsPlayerLoader   (gb.db.req / MT_Player_Load)
//         -> PlayerTable         (本分片玩家)
//         -> GateSelector        (同组 gate)
//         -> NatsRouteReporter   (gb.db.req / MT_Route_Set，db 写花名册)
//   gate --TCP 专线--> 分片 GameTcpHandlers -> EchoMessage 原路回包
//   shard 0 GameWorkerLogic.OnTick -> EtcdLoadReporter (汇总全部分片负载给 route.pick)
// ============================================================================
#include "GameWorkerLogic.h"

#include "game_login_service.h"
#include "game_nats_client.h"
#include "game_nats_handlers.h"
#include "game_shard.h"
#include "game_state.h"
#include "game_tcp_handlers.h"

#include <memory>

class GameApp : public ServerApp
{
public:
    GameApp(int argc, char* argv[]);
    ~GameApp() override = default;

protected:
    int OnServerInit() override;
    int OnCleanup() override;
    /// 注入 game 自己的逻辑 Worker（框架标准扩展点，按 shard 分别创建）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    // 每个逻辑 Worker 一片的玩家状态与适配层
    gb::ShardSet<gb::game::GameShard> shards_;
    // 周期负载上报（汇总所有分片，只由 shard 0 的 Worker 触发）
    std::shared_ptr<gb::game::EtcdLoadReporter> load_reporter_;
    /// 同组 gateway 的 etcd 发现目录（shard 0 Worker 启动 watch，登录时实时读取）
    std::shared_ptr<gb::ServiceDirectory>      gate_directory_;
    /// 在线 scene 实例目录 /gb/services/scene/（读 kcp_addr 选片候选）
    std::shared_ptr<gb::ServiceDirectory>      scene_directory_;
    /// 片归属解析（经 db 查 Redis gb:slices，不做本地快照 / 不订 pub/sub）
    std::shared_ptr<gb::game::ISliceResolver>  slice_resolver_;
};
