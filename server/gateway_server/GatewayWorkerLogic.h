#pragma once
// ============================================================================
// server/gateway_server/GatewayWorkerLogic.h — gate 的逻辑 Worker（生命周期编排）
//
// 与 db / game 对称：CreateWorkerLogic() 早于 OnServerInit()，因此统一持有
// 「指向 App 成员的指针」延迟解引用。
// ============================================================================
#include "gateway_state.h"
#include "game_link_manager.h"
#include "gateway_handlers.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class GatewayWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        const std::shared_ptr<gb::gateway::GatewayHandlers>*   handlers{nullptr};
        const std::shared_ptr<gb::gateway::GameLinkManager>*    links{nullptr};
        const std::shared_ptr<gb::gateway::SessionTable>*       sessions{nullptr};
        const std::shared_ptr<gb::gateway::PendingReplyTable>*  pending{nullptr};
        gb::gateway::HeartbeatPolicy                            heartbeat;
    };

    explicit GatewayWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    /// 每秒一次的会话维护：漏报 / idle 超时 / 等待表过期。
    void Maintain();

    Deps  deps_;
    float since_maintain_{0.0f};
};
