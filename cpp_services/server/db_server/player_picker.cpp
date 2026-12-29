module;
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include <string>
#include <vector>
#include <mutex>
#include <map>
#include <utility>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <set>
module gb.server.db.core;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
namespace gb
{

namespace
{

/// 环体上限：权重通常很小（1..100），只有极端权重和才触发等比压缩。
constexpr std::size_t kMaxRingNodes = 65536;

} // namespace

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
    std::lock_guard<std::mutex> lock(mutex_);
    ring_.clear();
}

bool PlayerPicker::Init(const std::map<int, int>& group_weights,
                        int virtual_nodes, std::string& err)
{
    if (group_weights.empty())
    {
        err = "player_picker: 组权重为空，无法构建 hash 环";
        return false;
    }
    if (virtual_nodes < 1 || virtual_nodes > 4096)
    {
        err = "player_picker: virtual_nodes 非法 " + std::to_string(virtual_nodes);
        return false;
    }

    uint64_t total_weight = 0;
    for (const auto& [id, weight] : group_weights)
    {
        if (id < 1)
        {
            err = "player_picker: 组号非法 " + std::to_string(id);
            return false;
        }
        if (weight < 1)
        {
            err = "player_picker: group " + std::to_string(id) + " 的 weight 非法";
            return false;
        }
        total_weight += static_cast<uint64_t>(weight);
    }

    const uint64_t wanted =
        total_weight * static_cast<uint64_t>(virtual_nodes);
    const bool capped = wanted > kMaxRingNodes;

    std::vector<std::pair<uint64_t, int>> ring;
    ring.reserve(static_cast<std::size_t>(capped ? kMaxRingNodes : wanted));
    for (const auto& [id, weight] : group_weights)
    {
        std::size_t nodes =
            static_cast<std::size_t>(weight) * static_cast<std::size_t>(virtual_nodes);
        if (capped)
        {
            nodes = static_cast<std::size_t>(
                (static_cast<uint64_t>(nodes) * kMaxRingNodes) / wanted);
            if (nodes < 1)
                nodes = 1;
        }
        for (std::size_t i = 0; i < nodes; ++i)
        {
            ring.emplace_back(
                Hash("group:" + std::to_string(id) + ":vn:" + std::to_string(i)), id);
        }
    }
    std::sort(ring.begin(), ring.end());

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_.swap(ring);
    }
    return true;
}

int PlayerPicker::PickGroupLocked(uint64_t player_id) const
{
    if (ring_.empty())
        return -1;
    const uint64_t h = Hash("player:" + std::to_string(player_id));
    auto it = std::lower_bound(ring_.begin(), ring_.end(), h,
                               [](const std::pair<uint64_t, int>& a, uint64_t v) {
                                   return a.first < v;
                               });
    if (it == ring_.end())
        it = ring_.begin(); // 回绕
    return it->second;
}

int PlayerPicker::PickGroup(uint64_t player_id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return PickGroupLocked(player_id);
}

std::vector<std::pair<uint64_t, int>> PlayerPicker::Ring() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ring_;
}

std::size_t PlayerPicker::RingSize() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ring_.size();
}

bool PlayerPicker::PickGame(uint64_t player_id, const std::vector<GameNode>& nodes,
                            GameNode& out, std::string& err) const
{
    int group = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        group = PickGroupLocked(player_id);
    }
    if (group < 0)
    {
        err = "player_picker: hash 环未初始化（无在线 game 或组权重为空）";
        return false;
    }
    const GameNode* best       = nullptr;
    double          best_ratio = std::numeric_limits<double>::max();
    for (const auto& n : nodes)
    {
        if (n.group != group || !n.healthy)
            continue;
        const int base_cap = n.capacity > 0 ? n.capacity : 1;
        const int weight   = n.weight > 0 ? n.weight : 1;
        // 权重越大的机器有效容量越大：同样负载下更闲，分到更多玩家。
        const double eff_cap = static_cast<double>(base_cap) * weight;
        if (static_cast<double>(n.load) >= eff_cap)
            continue;
        const double ratio = static_cast<double>(n.load) / eff_cap;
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
