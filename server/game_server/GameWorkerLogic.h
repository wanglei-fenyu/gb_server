#pragma once
// ============================================================================
// server/game_server/GameWorkerLogic.h — game 的逻辑 Worker（只做生命周期编排）
//
// 与 db 侧对称：CreateWorkerLogic() 发生在 OnInit（早于 OnServerInit），
// 而 OnStartup() 发生在 App::Run（此时模块已构造完成、NetworkManager 尚未
// Freeze），因此这里持有「指向 App 成员的指针」延迟解引用，不在构造期取模块。
// ============================================================================
#include "game_nats_client.h"
#include "game_nats_handlers.h"
#include "game_tcp_handlers.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class GameWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        const std::shared_ptr<gb::game::GameNatsHandlers>*  nats{nullptr};
        const std::shared_ptr<gb::game::GameTcpHandlers>*   tcp{nullptr};
        const std::shared_ptr<gb::game::EtcdLoadReporter>*  load{nullptr};
        int                                                report_interval_sec{5};
    };

    explicit GameWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps  deps_;
    float since_report_{0.0f};
};
