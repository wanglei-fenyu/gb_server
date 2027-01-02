module;

#include <functional>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <chrono>
#include <string>
#include <string_view>
#include <atomic>
#include <asio.hpp>
#include <asio/error.hpp>
#include <unordered_map>
#include <vector>
#include <mutex>
module gb.server.scene.core;
import gb.base.security;
import gb.net.io;
import gb.runtime.worker;
namespace gb::scene
{

namespace
{

int64_t AuthNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

SceneShard::SceneShard(size_t shard_index, size_t shard_count)
    : shard_index_(shard_index), shard_count_(shard_count)
{
}

bool SceneShard::OwnsWorker(uint32_t worker_index) const
{
    return worker_index != 0 && worker_index == shard_index_ + 1;
}

bool SceneShard::RemovePlayerFromCurrentScene(uint64_t player_id, uint64_t* old_scene_id,
                                               gb::SessionPtr* old_session)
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
    {
        if (old_session)
        {
            auto player_it = sit->second.players.find(player_id);
            if (player_it != sit->second.players.end())
                *old_session = player_it->second.session;
        }
        sit->second.players.erase(player_id);
    }
    return true;
}

uint64_t SceneShard::Enter(uint64_t player_id, uint64_t scene_id,
                           const gb::SessionPtr& session, int64_t now_ms,
                           uint64_t epoch, uint64_t enter_generation)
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
    player.player_id        = player_id;
    player.session          = session;
    player.epoch            = epoch;
    player.enter_generation = enter_generation;
    player.entered_ms       = now_ms;
    player.last_active_ms   = now_ms;
    player.miss_count       = 0;
    scene.players[player_id] = std::move(player);
    player_scene_[player_id] = scene_id;
    return previous;
}

bool SceneShard::Leave(uint64_t player_id, uint64_t* left_scene_id,
                       gb::SessionPtr* removed_session)
{
    return RemovePlayerFromCurrentScene(player_id, left_scene_id, removed_session);
}

bool SceneShard::EvictPlayer(uint64_t player_id, uint64_t* removed_scene_id,
                             gb::SessionPtr* removed_session)
{
    uint64_t scene_id = 0;
    if (!RemovePlayerFromCurrentScene(player_id, &scene_id, removed_session))
        return false;
    if (removed_scene_id)
        *removed_scene_id = scene_id;
    if (scene_id != 0)
        DestroySceneIfEmpty(scene_id);
    return true;
}

uint64_t SceneShard::FindPlayerBySession(const gb::Session* session) const
{
    if (!session)
        return 0;
    for (const auto& [scene_id, scene] : scenes_)
    {
        (void)scene_id;
        for (const auto& [player_id, player] : scene.players)
        {
            if (player.session.get() == session)
                return player_id;
        }
    }
    return 0;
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

ScenePlayer* SceneShard::FindPlayer(uint64_t player_id)
{
    const uint64_t scene_id = SceneOf(player_id);
    if (scene_id == 0)
        return nullptr;
    auto sit = scenes_.find(scene_id);
    if (sit == scenes_.end())
        return nullptr;
    auto pit = sit->second.players.find(player_id);
    return pit == sit->second.players.end() ? nullptr : &pit->second;
}

const ScenePlayer* SceneShard::FindPlayer(uint64_t player_id) const
{
    const uint64_t scene_id = SceneOf(player_id);
    if (scene_id == 0)
        return nullptr;
    auto sit = scenes_.find(scene_id);
    if (sit == scenes_.end())
        return nullptr;
    auto pit = sit->second.players.find(player_id);
    return pit == sit->second.players.end() ? nullptr : &pit->second;
}

uint64_t SceneShard::EpochOf(uint64_t player_id) const
{
    const ScenePlayer* player = FindPlayer(player_id);
    return player ? player->epoch : 0;
}

uint64_t SceneShard::EnterGenerationOf(uint64_t player_id) const
{
    const ScenePlayer* player = FindPlayer(player_id);
    return player ? player->enter_generation : 0;
}

gb::SessionPtr SceneShard::SessionOf(uint64_t player_id) const
{
    const ScenePlayer* player = FindPlayer(player_id);
    return player ? player->session : gb::SessionPtr{};
}

bool SceneShard::MatchesOrAdoptEpoch(uint64_t player_id, uint64_t epoch)
{
    ScenePlayer* player = FindPlayer(player_id);
    if (!player)
        return false;
    if (player->epoch != 0)
        return player->epoch == epoch;
    if (epoch != 0)
        player->epoch = epoch;
    return true;
}

bool SceneShard::MatchesOfflineEpoch(uint64_t player_id, uint64_t notify_epoch) const
{
    const ScenePlayer* player = FindPlayer(player_id);
    return player != nullptr && notify_epoch != 0 && player->epoch == notify_epoch;
}

bool SceneShard::EvictStaleCopy(uint64_t player_id, uint64_t current_generation,
                                uint64_t* removed_scene_id,
                                gb::SessionPtr* removed_session)
{
    ScenePlayer* player = FindPlayer(player_id);
    if (!player || player->enter_generation >= current_generation)
        return false;
    uint64_t scene_id = 0;
    if (!RemovePlayerFromCurrentScene(player_id, &scene_id, removed_session))
        return false;
    if (removed_scene_id)
        *removed_scene_id = scene_id;
    return true;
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

bool SceneShard::TouchPlayer(uint64_t player_id, const gb::SessionPtr& session, int64_t now_ms)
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
    if (session && pit->second.session && pit->second.session != session)
        return false; // 已被新连接替换的旧会话不能给当前玩家续命
    if (session && !pit->second.session)
        pit->second.session = session;
    pit->second.last_active_ms = now_ms;
    pit->second.miss_count     = 0;
    return true;
}

std::vector<SceneTimeoutPlayer> SceneShard::TakeHeartbeatMissed(
    int64_t now_ms, const SceneHeartbeatPolicy& policy)
{
    std::vector<SceneTimeoutPlayer> timed_out;
    if (policy.IntervalMs() <= 0 || policy.miss <= 0)
        return timed_out;
    const int64_t interval_ms = policy.IntervalMs();
    const int64_t timeout_ms  = interval_ms * policy.miss;
    // 先收集再移除：遍历过程中不能改 unordered_map
    for (auto& [scene_id, scene] : scenes_)
    {
        for (auto& [player_id, player] : scene.players)
        {
            const int64_t elapsed = now_ms - player.last_active_ms;
            if (elapsed <= 0)
            {
                player.miss_count = 0;
                continue;
            }
            // 漏报次数 = 经过的完整心跳间隔数，与 tick 频率无关。
            const int missed = static_cast<int>(elapsed / interval_ms);
            player.miss_count = missed > policy.miss ? policy.miss : missed;
            if (elapsed >= timeout_ms)
                timed_out.push_back(SceneTimeoutPlayer{player_id, scene_id, player.session,
                                                       player.epoch, player.enter_generation});
        }
    }
    for (const auto& entry : timed_out)
        RemovePlayerFromCurrentScene(entry.player_id, nullptr, nullptr);
    for (const auto& entry : timed_out)
        DestroySceneIfEmpty(entry.scene_id);
    return timed_out;
}

std::vector<SceneTimeoutPlayer> SceneShard::TakeIdleExpired(
    int64_t now_ms, const SceneHeartbeatPolicy& policy)
{
    std::vector<SceneTimeoutPlayer> expired;
    if (policy.IdleTimeoutMs() <= 0)
        return expired;
    for (const auto& [scene_id, scene] : scenes_)
    {
        for (const auto& [player_id, player] : scene.players)
        {
            if (now_ms - player.last_active_ms > policy.IdleTimeoutMs())
                expired.push_back(SceneTimeoutPlayer{player_id, scene_id, player.session,
                                                    player.epoch, player.enter_generation});
        }
    }
    for (const auto& entry : expired)
        RemovePlayerFromCurrentScene(entry.player_id, nullptr, nullptr);
    for (const auto& entry : expired)
        DestroySceneIfEmpty(entry.scene_id);
    return expired;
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

// ── SceneAuthCache ──────────────────────────────────────────────────────────

SceneAuthCache& SceneAuthCache::Instance()
{
    static SceneAuthCache inst;
    return inst;
}

SceneAuthCache::Shard& SceneAuthCache::ShardFor(const gb::Session* session)
{
    const uintptr_t raw = reinterpret_cast<uintptr_t>(session);
    return shards_[(raw >> 4) & (kShardCount - 1)];
}

bool SceneAuthCache::IsAuthed(const gb::SessionPtr& session, uint64_t player_id,
                              std::string_view token, bool check_token,
                              uint64_t* out_epoch)
{
    if (!session)
        return false;
    auto& shard = ShardFor(session.get());
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto& entries = shard.entries;
    auto  it      = entries.find(session.get());
    if (it == entries.end())
        return false;
    auto locked = it->second.session.lock();
    if (!locked || locked != session || session->is_closed())
    {
        entries.erase(it);
        return false;
    }
    if (it->second.pending || it->second.player_id != player_id)
        return false;
    if (check_token && !gb::security::ConstantTimeEquals(it->second.token, token))
        return false;
    it->second.touched_ms = AuthNowMs();
    if (out_epoch)
        *out_epoch = it->second.epoch;
    return true;
}

uint64_t SceneAuthCache::BeginVerify(const gb::SessionPtr& session, uint64_t player_id)
{
    if (!session || session->is_closed())
        return 0;
    auto& shard = ShardFor(session.get());
    std::lock_guard<std::mutex> lock(shard.mutex);
    const int64_t now = AuthNowMs();
    auto it = shard.entries.find(session.get());
    if (it != shard.entries.end())
    {
        auto locked = it->second.session.lock();
        if (!locked || locked != session)
        {
            shard.entries.erase(it);
        }
        else if (it->second.pending && now - it->second.pending_ms < kPendingTimeoutMs)
        {
            return 0;
        }
    }
    Entry e;
    e.session    = session;
    e.player_id  = player_id;
    e.generation = next_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
    e.pending    = true;
    e.pending_ms = now;
    const uint64_t generation = e.generation;
    shard.entries[session.get()] = std::move(e);
    return generation;
}

bool SceneAuthCache::Commit(const gb::SessionPtr& session, uint64_t player_id,
                            const std::string& token, uint64_t epoch, uint64_t generation)
{
    if (!session || session->is_closed() || generation == 0)
        return false;
    auto& shard = ShardFor(session.get());
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.entries.find(session.get());
    if (it == shard.entries.end())
        return false;
    auto locked = it->second.session.lock();
    if (!locked || locked != session)
    {
        shard.entries.erase(it);
        return false;
    }
    if (session->is_closed())
    {
        shard.entries.erase(it);
        return false;
    }
    if (!it->second.pending || it->second.generation != generation ||
        it->second.player_id != player_id)
        return false;
    it->second.token       = token;
    it->second.epoch       = epoch;
    it->second.pending     = false;
    it->second.pending_ms  = 0;
    it->second.verified_ms = AuthNowMs();
    it->second.touched_ms  = it->second.verified_ms;
    return true;
}

bool SceneAuthCache::Fail(const gb::SessionPtr& session, uint64_t generation)
{
    if (!session || generation == 0)
        return false;
    auto& shard = ShardFor(session.get());
    std::lock_guard<std::mutex> lock(shard.mutex);
    auto it = shard.entries.find(session.get());
    if (it == shard.entries.end())
        return false;
    auto locked = it->second.session.lock();
    if (!locked || locked != session)
    {
        shard.entries.erase(it);
        return false;
    }
    if (!it->second.pending || it->second.generation != generation)
        return false;
    if (session->is_closed())
    {
        shard.entries.erase(it);
        return false;
    }
    shard.entries.erase(it);
    return true;
}

void SceneAuthCache::Erase(const gb::Session* session)
{
    if (!session)
        return;
    auto& shard = ShardFor(session);
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.entries.erase(session);
}

void SceneAuthCache::Prune(int64_t now_ms)
{
    for (auto& shard : shards_)
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        for (auto it = shard.entries.begin(); it != shard.entries.end();)
        {
            const auto& e = it->second;
            auto locked = e.session.lock();
            if (!locked || locked->is_closed() ||
                (e.verified_ms > 0 && now_ms - e.touched_ms > kEntryTtlMs))
                it = shard.entries.erase(it);
            else
                ++it;
        }
    }
}

// ── SceneEnterTable ─────────────────────────────────────────────────────────

SceneEnterTable& SceneEnterTable::Instance()
{
    static SceneEnterTable table;
    return table;
}

SceneEnterTable::Ticket SceneEnterTable::Begin(uint64_t player_id, uint32_t owner_worker, uint64_t epoch)
{
    if (player_id == 0 || owner_worker == 0)
        return Ticket{};
    std::lock_guard<std::mutex> lock(mutex_);
    Ticket ticket;
    ticket.player_id    = player_id;
    ticket.owner_worker = owner_worker;
    ticket.epoch        = epoch;
    auto it = entries_.find(player_id);
    if (it != entries_.end())
    {
        ticket.previous_worker = it->second.owner_worker;
        const uint64_t recorded_epoch = it->second.epoch;
        if (epoch == 0)
        {
            // 跨实例切图请求没有 token：沿用该玩家已记录的 epoch，避免把已知代次覆盖成未知。
            ticket.epoch = recorded_epoch;
        }
        else if (recorded_epoch != 0 && epoch < recorded_epoch)
        {
            // 旧登录的迟到 enter：不登记、不替换最新记录。
            return Ticket{player_id, 0, owner_worker, 0, ticket.previous_worker};
        }
    }
    ticket.generation = ++next_generation_;
    entries_[player_id] = Entry{ticket.generation, owner_worker, ticket.epoch};
    return ticket;
}

bool SceneEnterTable::IsCurrent(const Ticket& ticket) const
{
    if (ticket.generation == 0 || ticket.player_id == 0)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(ticket.player_id);
    if (it == entries_.end())
        return false;
    return it->second.generation == ticket.generation && it->second.owner_worker == ticket.owner_worker;
}

bool SceneEnterTable::RunIfCurrent(const Ticket& ticket, const std::function<void()>& fn)
{
    if (ticket.generation == 0 || ticket.player_id == 0)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(ticket.player_id);
    if (it == entries_.end() || it->second.generation != ticket.generation ||
        it->second.owner_worker != ticket.owner_worker)
        return false;
    if (fn)
        fn();
    return true;
}

bool SceneEnterTable::EndIfCurrent(uint64_t player_id, uint64_t generation)
{
    if (player_id == 0 || generation == 0)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(player_id);
    if (it == entries_.end() || it->second.generation != generation)
        return false;
    entries_.erase(it);
    return true;
}

uint64_t SceneEnterTable::CurrentGeneration(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(player_id);
    return it == entries_.end() ? 0 : it->second.generation;
}

uint32_t SceneEnterTable::CurrentOwner(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = entries_.find(player_id);
    return it == entries_.end() ? 0 : it->second.owner_worker;
}

size_t SceneEnterTable::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

void SceneEnterTable::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

} // namespace gb::scene
