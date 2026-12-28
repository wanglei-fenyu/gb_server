#pragma once
// ============================================================================
// server/gateway_server/GatewayWorkerLogic.h — gate 的逻辑 Worker（生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 GatewayShard
// （会话表 / 等待表 / 处理器），同玩家的消息固定落到同一片。
// ============================================================================
#include "game_discovery.h"
#include "gateway_shard.h"
#include "worker/sharding.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class GatewayWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::gateway::GatewayShard>* shards{nullptr};
        size_t                                          shard_index{0};
        gb::gateway::HeartbeatPolicy                    heartbeat;
        /// App 成员 discovery_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 发现器在 OnStartup() 时（仅 shard 0）启动。
        const std::shared_ptr<gb::gateway::GameDiscovery>* discovery{nullptr};
    };

    explicit GatewayWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    /// 每秒一次的会话维护：漏报 / idle 超时 / 等待表过期（仅本分片），
    /// 并在 shard 0 定期巡检 game 专线，补连意外断开的连接。
    void Maintain(float elapsed);

    Deps                                      deps_;
    std::shared_ptr<gb::gateway::GatewayShard> shard_;
    float                                     since_maintain_{0.0f};
    float                                     since_links_check_{0.0f};
};
