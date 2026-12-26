#pragma once
// ============================================================================
// server/db_server/DbWorkerLogic.h — db 服务的逻辑 Worker（只做生命周期编排）
// ============================================================================
#include "db_nats_handlers.h"
#include "worker/worker_logic_interface.h"

#include <memory>

class DbWorkerLogic : public gb::IWorkerLogic
{
public:
    /// 持有指向 DbServer 成员的指针：CreateWorkerLogic() 早于 OnServerInit()，
    /// handlers 在 OnStartup()（App::Run 阶段）时已就绪，此处延迟解引用。
    explicit DbWorkerLogic(const std::shared_ptr<gb::db::DbNatsHandlers>* handlers);

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    const std::shared_ptr<gb::db::DbNatsHandlers>* handlers_{nullptr};
};
