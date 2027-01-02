module;

#include <source_location>
#include <string>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <mutex>
#include <vector>
#include <functional>
#include <utility>
module gb.server.gateway.app;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.base;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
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
        gb::log::Error(std::source_location::current(), "GatewayWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    // 注册监听：在各自 Worker 线程内登记到本 Worker 槽位（NetworkManager::Freeze 之前）。
    shard_->handlers->Register();
    // etcd 发现只由 shard 0 的 Worker 驱动：watch / ls 回调都回投到本线程，
    // 其他分片只通过 GameLinkManager::Send/Has 读原子快照访问链路表。
    // Worker 线程早于 ServerApp::BootstrapServices 启动，etcd 可能还未连接，
    // 此时先记下并交给 OnUpdate 在连接就绪后重试。
    EnsureDiscoveryStarted();
    EnsureDbDiscoveryStarted();
    gb::log::Info(std::source_location::current(), "GatewayWorkerLogic: shard {}/{} started", deps_.shard_index,
             deps_.shards ? deps_.shards->Size() : 1);
    return 0;
}

bool GatewayWorkerLogic::EnsureDiscoveryStarted()
{
    if (discovery_started_)
        return true;
    if (deps_.shard_index != 0 || !deps_.discovery || !*deps_.discovery)
        return false;

    std::string err;
    if (!(*deps_.discovery)->Start(err))
    {
        ++discovery_retry_attempts_;
        if (!discovery_wait_logged_ || discovery_retry_attempts_ % 60 == 0)
        {
            gb::log::Warn(std::source_location::current(),
                          "GatewayWorkerLogic: game discovery not ready (attempt {}), will retry after etcd connects: {}",
                          discovery_retry_attempts_, err);
            discovery_wait_logged_ = true;
        }
        return false;
    }
    discovery_started_ = true;
    gb::log::Info(std::source_location::current(), "GatewayWorkerLogic: game discovery started");
    return true;
}

bool GatewayWorkerLogic::EnsureDbDiscoveryStarted()
{
    if (db_discovery_started_)
        return true;
    if (deps_.shard_index != 0 || !deps_.db_discovery || !*deps_.db_discovery)
        return false;

    std::string err;
    if (!(*deps_.db_discovery)->Start(err))
    {
        ++db_discovery_retry_attempts_;
        if (!db_discovery_wait_logged_ || db_discovery_retry_attempts_ % 60 == 0)
        {
            gb::log::Warn(std::source_location::current(),
                          "GatewayWorkerLogic: db discovery not ready (attempt {}), route.del will fall back to db.req: {}",
                          db_discovery_retry_attempts_, err);
            db_discovery_wait_logged_ = true;
        }
        return false;
    }
    db_discovery_started_ = true;
    gb::log::Info(std::source_location::current(), "GatewayWorkerLogic: db discovery started ({})",
                  (*deps_.db_discovery)->Prefix());
    return true;
}

int GatewayWorkerLogic::OnUpdate(float /*elapsed*/)
{
    EnsureDiscoveryStarted();
    EnsureDbDiscoveryStarted();
    return 0;
}

int GatewayWorkerLogic::OnTick(float elapsed)
{
    since_maintain_ += elapsed;
    if (since_maintain_ < 1.0f)
        return 0;
    const float step = since_maintain_;
    since_maintain_  = 0.0f;
    Maintain(step);
    return 0;
}

void GatewayWorkerLogic::Maintain(float elapsed)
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
            gb::log::Warn(std::source_location::current(), "GatewayWorkerLogic: heartbeat miss player={} shard={} kicked",
                     cs.player_id, deps_.shard_index);
            if (shard_->handlers)
                shard_->handlers->NotifyOffline(cs, "heartbeat_timeout");
            CloseSessionAsync(cs.session);
        }
        // 长时间无活跃（idle 超时）：同样通知并关闭连接。
        const auto expired = shard_->sessions->TakeExpired(now, deps_.heartbeat);
        for (const auto& cs : expired)
        {
            gb::log::Warn(std::source_location::current(), "GatewayWorkerLogic: idle timeout player={} shard={} removed",
                     cs.player_id, deps_.shard_index);
            if (shard_->handlers)
                shard_->handlers->NotifyOffline(cs, "idle_timeout");
            CloseSessionAsync(cs.session);
        }
    }
    if (shard_->pending)
        shard_->pending->Expire(now, 30000);
    // 周期复核绑定会话是否仍有效（顶号/过期/登出后旧连接被踢；raw Mail/Chat 旁路随绑定一起失效）。
    if (shard_->handlers)
        shard_->handlers->RevalidateSessions(now);

    // etcd 只在注册/负载变化时 PUT，单纯 lease keepalive 不产生 watch 事件；
    // 若 gateway -> game 专线因 IO 错误断开，仅靠 watch 无法及时补连。
    // 由 shard 0 每 1s 巡检一次链路表，发现断链立即重连，保证每个 game
    // 稳定保持来自各 gateway 的专线。
    if (deps_.shard_index == 0 && deps_.discovery && *deps_.discovery)
    {
        since_links_check_ += elapsed;
        if (since_links_check_ >= 1.0f)
        {
            since_links_check_ = 0.0f;
            (*deps_.discovery)->Sync();
        }
    }
}

int GatewayWorkerLogic::OnCleanup()
{
    gb::log::Info(std::source_location::current(), "GatewayWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
