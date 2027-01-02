module;

#include <string>
#include <vector>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <map>
#include <functional>
#include <memory>
module gb.server.game.core;
import gb.middleware.etcd;
namespace gb::game
{

bool PlayerTable::Add(const GamePlayer& p, std::string& err)
{
    if (p.player_id == 0 || p.group < 0 || p.game_instance <= 0)
    {
        err = "player_table: 玩家字段非法";
        return false;
    }
    const auto it = players_.find(p.player_id);
    if (it != players_.end() && p.epoch < it->second.epoch)
    {
        err = "player_table: 拒绝旧 epoch";
        return false;
    }
    const bool inserted    = (it == players_.end());
    players_[p.player_id] = p;
    if (inserted)
        size_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool PlayerTable::Remove(uint64_t player_id)
{
    if (players_.erase(player_id) > 0)
    {
        size_.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool PlayerTable::RemoveIfEpoch(uint64_t player_id, uint64_t epoch)
{
    const auto it = players_.find(player_id);
    if (it == players_.end() || it->second.epoch != epoch)
        return false;
    players_.erase(it);
    size_.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void PlayerTable::Clear()
{
    players_.clear();
    size_.store(0, std::memory_order_relaxed);
}

const GamePlayer* PlayerTable::Find(uint64_t player_id) const
{
    const auto it = players_.find(player_id);
    return it == players_.end() ? nullptr : &it->second;
}

OfflineOutcome RemovePlayerOnOffline(PlayerTable& players, uint64_t player_id, uint64_t epoch)
{
    if (player_id == 0)
        return OfflineOutcome::NotFound;
    const GamePlayer* p = players.Find(player_id);
    if (!p)
        return OfflineOutcome::NotFound;
    if (epoch != 0 && p->epoch != epoch)
        return OfflineOutcome::StaleEpoch;
    players.Remove(player_id);
    return OfflineOutcome::Removed;
}

std::string GateSelector::Select(const std::vector<std::string>& gates) const
{
    if (gates.empty())
        return {};
    const std::string chosen = gates[cursor_ % gates.size()];
    cursor_ = (cursor_ + 1) % gates.size();
    return chosen;
}

} // namespace gb::game
