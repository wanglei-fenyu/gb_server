// ============================================================================
// gb.contracts : db_owner — 玩家到 db 实例的稳定归属（纯逻辑，无 IO）
// ============================================================================
module;
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

export module gb.contracts : db_owner;
export {
// ============================================================================
// db_owner.cppm — player_id → db 实例选择
//
// 规则（Go login 侧必须保持一致）：
//   1. 只考虑 instance_id > 0 的在线 db 实例；
//   2. score = SplitMix64(player_id ^ (0x9e3779b97f4a7c15 * instance_id))；
//   3. 取 score 最大的实例；score 相同时取较小的 instance_id；
//   4. 变更/故障时按 score 降序依次尝试候选。
//
// 采用 rendezvous hash 而不是 % N：db 实例增减时只迁移约 1/N 的玩家。
// 这里不访问 etcd/NATS；调用方从自己的 ServiceDirectory 提供在线实例列表。
// ============================================================================

namespace gb::contracts
{

inline uint64_t DbOwnerSplitMix64(uint64_t x) noexcept
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline uint64_t DbOwnerScore(uint64_t player_id, int instance_id) noexcept
{
    return DbOwnerSplitMix64(player_id ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(instance_id)));
}

/// 返回 player_id 的候选 db 实例（score 降序、score 相同按实例号升序）。
/// 调用方应以第一个作为当前 owner，失败时按顺序尝试下一个。
inline std::vector<int> RankDbOwners(uint64_t player_id, const std::vector<int>& instance_ids)
{
    std::vector<std::pair<uint64_t, int>> scored;
    scored.reserve(instance_ids.size());
    for (int id : instance_ids)
    {
        if (id > 0)
            scored.emplace_back(DbOwnerScore(player_id, id), id);
    }
    std::sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first)
            return a.first > b.first;
        return a.second < b.second;
    });
    std::vector<int> out;
    out.reserve(scored.size());
    for (const auto& [score, id] : scored)
    {
        (void)score;
        if (out.empty() || out.back() != id)
            out.push_back(id);
    }
    return out;
}

/// 当前 owner；没有合法实例时返回 0。
inline int SelectDbOwner(uint64_t player_id, const std::vector<int>& instance_ids)
{
    const auto ranked = RankDbOwners(player_id, instance_ids);
    return ranked.empty() ? 0 : ranked.front();
}

} // namespace gb::contracts
}
