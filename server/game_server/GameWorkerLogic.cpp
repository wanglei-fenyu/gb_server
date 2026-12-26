#include "GameWorkerLogic.h"

#include "log/log.h"

int GameWorkerLogic::OnStartup()
{
    // 注册处理器必须在 NetworkManager::Freeze() 之前（App::Run 保证该顺序）。
    if (deps_.nats && *deps_.nats)
        (*deps_.nats)->Register();
    if (deps_.tcp && *deps_.tcp)
        (*deps_.tcp)->Register();
    LOG_INFO("GameWorkerLogic: handlers registered");
    return 0;
}

int GameWorkerLogic::OnUpdate(float /*elapsed*/) { return 0; }

int GameWorkerLogic::OnTick(float elapsed)
{
    if (!deps_.load || !*deps_.load)
        return 0;
    since_report_ += elapsed;
    if (since_report_ < static_cast<float>(deps_.report_interval_sec))
        return 0;
    since_report_ = 0.0f;
    std::string err;
    if (!(*deps_.load)->Report(err))
        LOG_WARN("GameWorkerLogic: etcd load report failed: {}", err);
    return 0;
}

int GameWorkerLogic::OnCleanup()
{
    LOG_INFO("GameWorkerLogic: cleanup");
    return 0;
}
