#include "DbWorkerLogic.h"

#include "log/log.h"

DbWorkerLogic::DbWorkerLogic(const std::shared_ptr<gb::db::DbNatsHandlers>* handlers)
    : handlers_(handlers)
{
}

int DbWorkerLogic::OnStartup()
{
    // OnStartup 在 App::Run() 的 Freeze() 之前、所属 Worker 线程内执行：
    // 这是框架设计好的「注册消息处理器」位置。
    if (handlers_ && *handlers_)
        (*handlers_)->Register();
    LOG_INFO("DbWorkerLogic: startup");
    return 0;
}

int DbWorkerLogic::OnUpdate(float /*elapsed*/)
{
    return 0;
}

int DbWorkerLogic::OnTick(float /*elapsed*/)
{
    return 0;
}

int DbWorkerLogic::OnCleanup()
{
    LOG_INFO("DbWorkerLogic: cleanup");
    return 0;
}
