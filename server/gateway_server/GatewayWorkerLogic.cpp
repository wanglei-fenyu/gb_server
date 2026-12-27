#include "GatewayWorkerLogic.h"

#include "gateway_state.h"

#include "define/define.h"
#include "log/log.h"

namespace
{

/// 会话是 IO 对象，踢线关闭统一投递到它自己的 io_context 执行，避免跨线程操作 socket。
void CloseSessionAsync(const gb::SessionPtr& session)
{
    if (!session || session->is_closed())
        return;
    Asio::post(session->ioservice(), [session]() { session->ShutDown(); });
}

} // namespace

int GatewayWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_ || !shard_->handlers)
    {
        LOG_ERROR("GatewayWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    // 注册监听：在各自 Worker 线程内登记到本 Worker 槽位（NetworkManager::Freeze 之前）。
    shard_->handlers->Register();
    // etcd 发现只由 shard 0 的 Worker 驱动：watch / ls 回调都回投到本线程，
    // 其他分片只通过加锁后的 GameLinkManager::Send/Has 访问链路表。
    if (deps_.shard_index == 0 && deps_.discovery && *deps_.discovery)
    {
        std::string err;
        if (!(*deps_.discovery)->Start(err))
            LOG_WARN("GatewayWorkerLogic: game discovery not started: {}", err);
    }
    LOG_INFO("GatewayWorkerLogic: shard {}/{} started", deps_.shard_index,
             deps_.shards ? deps_.shards->Size() : 1);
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
    if (!shard_)
        return;
    const int64_t now = gb::gateway::NowMs();
    if (shard_->sessions)
    {
        // 心跳漏报：先通知同组 game / scene 玩家离线，再关闭 TCP 连接。
        const auto kicked = shard_->sessions->TakeMissed(now, deps_.heartbeat);
        for (const auto& cs : kicked)
        {
            LOG_WARN("GatewayWorkerLogic: heartbeat miss player={} shard={} kicked",
                     cs.player_id, deps_.shard_index);
            if (shard_->handlers)
                shard_->handlers->NotifyOffline(cs, "heartbeat_timeout");
            CloseSessionAsync(cs.session);
        }
        // 长时间无活跃（idle 超时）：同样通知并关闭连接。
        const auto expired = shard_->sessions->TakeExpired(now, deps_.heartbeat);
        for (const auto& cs : expired)
        {
            LOG_WARN("GatewayWorkerLogic: idle timeout player={} shard={} removed",
                     cs.player_id, deps_.shard_index);
            if (shard_->handlers)
                shard_->handlers->NotifyOffline(cs, "idle_timeout");
            CloseSessionAsync(cs.session);
        }
    }
    if (shard_->pending)
        shard_->pending->Expire(now, 30000);
}

int GatewayWorkerLogic::OnCleanup()
{
    LOG_INFO("GatewayWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
