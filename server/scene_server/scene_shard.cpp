#include "scene_shard.h"

namespace gb::scene
{

SceneShard::SceneShard(size_t shard_index, size_t shard_count)
    : shard_index_(shard_index), shard_count_(shard_count)
{
}

size_t SceneShard::OwnerShardOf(uint64_t scene_id, size_t shard_count)
{
    return gb::ShardIndexOf(scene_id, shard_count);
}

uint32_t SceneShard::OwnerWorkerOf(uint64_t scene_id, size_t shard_count)
{
    return static_cast<uint32_t>(gb::ShardWorkerIndex(scene_id, shard_count));
}

bool SceneShard::OwnsScene(uint64_t scene_id) const
{
    if (shard_count_ == 0)
        return false;
    return OwnerShardOf(scene_id, shard_count_) == shard_index_;
}

bool SceneShard::RemovePlayerFromCurrentScene(uint64_t player_id, uint64_t* old_scene_id)
{
    auto pit = player_scene_.find(player_id);
    if (pit == player_scene_.end())
        return false;
    const uint64_t scene_id = pit->second;
    player_scene_.erase(pit);
    if (old_scene_id)
        *old_scene_id = scene_id;
    auto sit = scenes_.find(scene_id);
    if (sit != scenes_.end())
        sit->second.players.erase(player_id);
    return true;
}

uint64_t SceneShard::Enter(uint64_t player_id, uint64_t scene_id,
                           const gb::SessionPtr& session, int64_t now_ms)
{
    uint64_t previous = 0;
    if (player_scene_.find(player_id) != player_scene_.end())
        RemovePlayerFromCurrentScene(player_id, &previous);

    auto it = scenes_.find(scene_id);
    if (it == scenes_.end())
    {
        SceneInstance instance;
        instance.scene_id       = scene_id;
        instance.created_ms     = now_ms;
        instance.last_active_ms = now_ms;
        it = scenes_.emplace(scene_id, std::move(instance)).first;
    }
    SceneInstance& scene = it->second;
    scene.last_active_ms = now_ms;

    ScenePlayer player;
    player.player_id  = player_id;
    player.session    = session;
    player.entered_ms = now_ms;
    scene.players[player_id] = std::move(player);
    player_scene_[player_id] = scene_id;
    return previous;
}

bool SceneShard::Leave(uint64_t player_id, uint64_t* left_scene_id)
{
    return RemovePlayerFromCurrentScene(player_id, left_scene_id);
}

bool SceneShard::EvictPlayer(uint64_t player_id, uint64_t* removed_scene_id)
{
    uint64_t scene_id = 0;
    if (!RemovePlayerFromCurrentScene(player_id, &scene_id))
        return false;
    if (removed_scene_id)
        *removed_scene_id = scene_id;
    if (scene_id != 0)
        DestroySceneIfEmpty(scene_id);
    return true;
}

uint64_t SceneShard::SceneOf(uint64_t player_id) const
{
    auto it = player_scene_.find(player_id);
    return it == player_scene_.end() ? 0 : it->second;
}

bool SceneShard::InScene(uint64_t player_id, uint64_t scene_id) const
{
    return SceneOf(player_id) == scene_id;
}

bool SceneShard::HasPlayer(uint64_t player_id) const
{
    return player_scene_.find(player_id) != player_scene_.end();
}

bool SceneShard::SetSession(uint64_t player_id, const gb::SessionPtr& session)
{
    const uint64_t scene_id = SceneOf(player_id);
    if (scene_id == 0)
        return false;
    auto sit = scenes_.find(scene_id);
    if (sit == scenes_.end())
        return false;
    auto pit = sit->second.players.find(player_id);
    if (pit == sit->second.players.end())
        return false;
    pit->second.session = session;
    return true;
}

SceneInstance* SceneShard::FindScene(uint64_t scene_id)
{
    auto it = scenes_.find(scene_id);
    return it == scenes_.end() ? nullptr : &it->second;
}

const SceneInstance* SceneShard::FindScene(uint64_t scene_id) const
{
    auto it = scenes_.find(scene_id);
    return it == scenes_.end() ? nullptr : &it->second;
}

void SceneShard::ForEachPlayerInScene(
    uint64_t scene_id,
    const std::function<void(uint64_t player_id, const gb::SessionPtr& session)>& fn) const
{
    if (!fn)
        return;
    auto it = scenes_.find(scene_id);
    if (it == scenes_.end())
        return;
    for (const auto& [player_id, player] : it->second.players)
        fn(player_id, player.session);
}

bool SceneShard::DestroySceneIfEmpty(uint64_t scene_id)
{
    auto it = scenes_.find(scene_id);
    if (it == scenes_.end())
        return false;
    if (!it->second.players.empty())
        return false;
    scenes_.erase(it);
    return true;
}

void SceneShard::Clear()
{
    scenes_.clear();
    player_scene_.clear();
}

} // namespace gb::scene
