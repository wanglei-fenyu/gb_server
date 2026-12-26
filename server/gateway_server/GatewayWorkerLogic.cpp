#include "GatewayWorkerLogic.h"

#include "gateway_state.h"

#include "log/log.h"

int GatewayWorkerLogic::OnStartup()
{
    // 先注册监听（NetworkManager::Freeze 之前），再连同组 game 专线。
    if (deps_.handlers && *deps_.handlers)
        (*deps_.handlers)->Register();
    if (deps_.links && *deps_.links)
    {
        std::string err;
        if (!(*deps_.links)->Start(err))
            LOG_WARN("GatewayWorkerLogic: game links not started: {}", err);
    }
    LOG_INFO("GatewayWorkerLogic: started");
    return 0;
}

int GatewayWorkerLogic::OnUpdate(float /*elapsed*/) { return 0; }

int GatewayWorkerLogic::OnTick(float elapsed)
{
    since_maintain_ += elapsed;
    if (since_maintain_ < 1.0f)
        return 0;
    since_maintain_ = 0.0f;
    Maintain();
    return 0;
}

void GatewayWorkerLogic::Maintain()
{
    const int64_t now = gb::gateway::NowMs();
    if (deps_.sessions && *deps_.sessions)
    {
        const auto kicked = (*deps_.sessions)->TickMiss(now, deps_.heartbeat);
        for (uint64_t pid : kicked)
            LOG_WARN("GatewayWorkerLogic: heartbeat miss player={} kicked", pid);
        const auto expired = (*deps_.sessions)->Expire(now, deps_.heartbeat);
        for (uint64_t pid : expired)
            LOG_WARN("GatewayWorkerLogic: idle timeout player={} removed", pid);
    }
    if (deps_.pending && *deps_.pending)
        (*deps_.pending)->Expire(now, 30000);
}

int GatewayWorkerLogic::OnCleanup()
{
    if (deps_.links && *deps_.links)
        (*deps_.links)->Stop();
    LOG_INFO("GatewayWorkerLogic: cleanup");
    return 0;
}
