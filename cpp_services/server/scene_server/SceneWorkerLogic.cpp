module;
#include <source_location>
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

int SceneWorkerLogic::OnTick(float /*elapsed*/)
{
    if (!shard_)
        return 0;
    metrics_.SetInstances(worker_label_, shard_->SceneCount());
    metrics_.SetPlayers(worker_label_, shard_->PlayerCount());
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
