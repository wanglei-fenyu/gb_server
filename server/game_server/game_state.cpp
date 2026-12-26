#include "game_state.h"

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
    players_[p.player_id] = p;
    return true;
}

bool PlayerTable::Remove(uint64_t player_id)
{
    return players_.erase(player_id) > 0;
}

const GamePlayer* PlayerTable::Find(uint64_t player_id) const
{
    const auto it = players_.find(player_id);
    return it == players_.end() ? nullptr : &it->second;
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
