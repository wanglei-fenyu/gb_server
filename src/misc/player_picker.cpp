#include "misc/player_picker.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gb
{

uint64_t PlayerPicker::Hash(const std::string& s)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

void PlayerPicker::Clear()
{
    ring_.clear();
}

bool PlayerPicker::Init(const std::map<int, config::GroupDef>& groups,
                        int virtual_nodes, std::string& err)
{
    Clear();
    if (groups.empty())
    {
        err = "player_picker: groups 为空，无法构建 hash 环";
        return false;
    }
    if (virtual_nodes < 1 || virtual_nodes > 4096)
    {
        err = "player_picker: virtual_nodes 非法 " + std::to_string(virtual_nodes);
        return false;
    }
    for (const auto& [id, g] : groups)
    {
        if (g.weight < 1)
        {
            err = "player_picker: group " + std::to_string(id) + " 的 weight 非法";
            Clear();
            return false;
        }
        for (int i = 0; i < virtual_nodes * g.weight; ++i)
        {
            ring_.emplace_back(Hash("group:" + std::to_string(id) + ":vn:" + std::to_string(i)), id);
        }
    }
    std::sort(ring_.begin(), ring_.end());
    return true;
}

int PlayerPicker::PickGroup(uint64_t player_id) const
{
    if (ring_.empty())
        return -1;
    const uint64_t h = Hash("player:" + std::to_string(player_id));
    auto it = std::lower_bound(ring_.begin(), ring_.end(), h,
                               [](const std::pair<uint64_t, int>& a, uint64_t v) { return a.first < v; });
    if (it == ring_.end())
        it = ring_.begin(); // 回绕
    return it->second;
}

bool PlayerPicker::PickGame(uint64_t player_id, const std::vector<GameNode>& nodes,
                            GameNode& out, std::string& err) const
{
    const int group = PickGroup(player_id);
    if (group < 0)
    {
        err = "player_picker: hash 环未初始化";
        return false;
    }
    const GameNode* best = nullptr;
    double          best_ratio = std::numeric_limits<double>::max();
    for (const auto& n : nodes)
    {
        if (n.group != group || !n.healthy)
            continue;
        const int cap = n.capacity > 0 ? n.capacity : 1;
        if (n.load >= cap)
            continue;
        const double ratio = static_cast<double>(n.load) / cap;
        if (!best || ratio < best_ratio - 1e-12 ||
            (std::abs(ratio - best_ratio) <= 1e-12 && n.instance < best->instance))
        {
            best       = &n;
            best_ratio = ratio;
        }
    }
    if (!best)
    {
        err = "player_picker: group " + std::to_string(group) + " 无可用 game 实例";
        return false;
    }
    out = *best;
    return true;
}

} // namespace gb
