module;
#include <source_location>
#include <chrono>
#include <utility>

#include <string>
#include <memory>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <vector>
module gb.server.scene.app;
import gb.base.log;
import gb.base.metrics;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.scene.core;
namespace
{
int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace
int SceneWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_)
    {
        gb::log::Error(std::source_location::current(), "SceneWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    worker_label_ = std::to_string(deps_.shard_index + 1);

    handlers_ = std::make_shared<gb::scene::SceneHandlers>(
        shard_, deps_.shards, deps_.shard_index, deps_.shard_count, deps_.group,
        deps_.instance, deps_.kcp_addr);
    // 登记到 App 的「分片下标 → handlers」表：会话关闭回调（IO 线程）按它投递清理。
    if (deps_.handlers_by_shard && deps_.shard_index < deps_.handlers_by_shard->size())
        (*deps_.handlers_by_shard)[deps_.shard_index] = handlers_;
    // 注册处理器必须在 NetworkManager::Freeze() 之前（App::Run 保证该顺序）。
    handlers_->Register();

    metrics_.SetInstances(worker_label_, shard_->SceneCount());
    metrics_.SetPlayers(worker_label_, shard_->PlayerCount());

    gb::log::Info(std::source_location::current(), "SceneWorkerLogic: shard {}/{} started (owns worker={}, slices by SliceWorkerTable)",
             deps_.shard_index, deps_.shard_count, deps_.shard_index + 1);
    return 0;
}

int SceneWorkerLogic::OnUpdate(float /*elapsed*/)
{
    return 0;
}

int SceneWorkerLogic::OnTick(float elapsed)
{
    if (!shard_)
        return 0;
    metrics_.SetInstances(worker_label_, shard_->SceneCount());
    metrics_.SetPlayers(worker_label_, shard_->PlayerCount());

    // 场景直连心跳/idle 超时检测：OnTick 每帧调用，维护每秒跑一次。
    since_maintain_ += elapsed;
    if (since_maintain_ >= 1.0f)
    {
        since_maintain_ = 0.0f;
        if (handlers_)
            handlers_->Maintain(NowMs(), deps_.heartbeat);
    }
    return 0;
}

int SceneWorkerLogic::OnCleanup()
{
    gb::log::Info(std::source_location::current(), "SceneWorkerLogic: cleanup shard={} scenes={} players={}",
             deps_.shard_index, shard_ ? shard_->SceneCount() : 0,
             shard_ ? shard_->PlayerCount() : 0);
    handlers_.reset();
    shard_.reset();
    return 0;
}
