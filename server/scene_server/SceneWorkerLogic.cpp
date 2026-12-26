#include "SceneWorkerLogic.h"

#include "log/log.h"
#include "observability/metrics.h"

#include <utility>

int SceneWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_)
    {
        LOG_ERROR("SceneWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    worker_label_ = std::to_string(deps_.shard_index + 1);

    handlers_ = std::make_shared<gb::scene::SceneHandlers>(
        shard_, deps_.shards, deps_.shard_index, deps_.shard_count, deps_.group);
    // 注册处理器必须在 NetworkManager::Freeze() 之前（App::Run 保证该顺序）。
    handlers_->Register();

    gb::metrics::Registry::Instance().SetGauge(
        "gb_scene_instances", {{"worker", worker_label_}}, static_cast<double>(shard_->SceneCount()));
    gb::metrics::Registry::Instance().SetGauge(
        "gb_scene_players", {{"worker", worker_label_}}, static_cast<double>(shard_->PlayerCount()));

    LOG_INFO("SceneWorkerLogic: shard {}/{} started (owns scene_id % {} == {})",
             deps_.shard_index, deps_.shard_count, deps_.shard_count, deps_.shard_index);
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
    gb::metrics::Registry::Instance().SetGauge(
        "gb_scene_instances", {{"worker", worker_label_}}, static_cast<double>(shard_->SceneCount()));
    gb::metrics::Registry::Instance().SetGauge(
        "gb_scene_players", {{"worker", worker_label_}}, static_cast<double>(shard_->PlayerCount()));
    return 0;
}

int SceneWorkerLogic::OnCleanup()
{
    LOG_INFO("SceneWorkerLogic: cleanup shard={} scenes={} players={}",
             deps_.shard_index, shard_ ? shard_->SceneCount() : 0,
             shard_ ? shard_->PlayerCount() : 0);
    handlers_.reset();
    shard_.reset();
    return 0;
}
