// ============================================================================
// gb.server.db.core : player_picker — GameNode 与 PlayerPicker 首次登录选址
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

export module gb.server.db.core : player_picker;
import gb.base.metrics;
import gb.base.misc;
import gb.middleware.etcd;
import gb.middleware.postgres;
import gb.middleware.redis;
import gb.net.base;
export {
// ============================================================================
// server/db/core/player_picker/db_core-player_picker.cppm — 首次登录的 game 选址（纯逻辑，无 IO）
//
// 两级决策：
//   1) 玩家 ID 一致性 hash 落到组（每组的权重由在线 game 的 -w 权重汇总而来）
//   2) 组内按 load / (capacity * weight) 比例挑最闲的健康 game 实例
// 组权重来源：db 从 etcd 在线 game 快照实时聚合，不再读静态 groups 配置。
// 本类内部加锁，可被多个逻辑 Worker / HTTP 线程并发读取。
// ============================================================================

namespace gb
{

struct GameNode
{
    int         group{0};
    int         instance{0};
    int         load{0};
    int         capacity{0};
    bool        healthy{true};
    std::string subject;
    /// 机器性能权重（启动参数 -w，默认 1）；越大分到的组权重与组内流量越多。
    int         weight{1};
};

class PlayerPicker
{
public:
    /// 依据「组号 → 权重」与 virtual_nodes 构建 hash 环。
    /// 组权重越大环上虚拟节点越多；权重之和过大时等比压缩，避免环无限膨胀。
    bool Init(const std::map<int, int>& group_weights, int virtual_nodes,
              std::string& err);
    /// 清空环（无在线 game 时调用，之后 PickGroup 返回 -1）。
    void Clear();

    /// 玩家 ID → 组号；环为空返回 -1。
    int PickGroup(uint64_t player_id) const;

    /// 完整选址：先定组再挑组内最闲实例；无可用实例返回 false 并写 err。
    bool PickGame(uint64_t player_id, const std::vector<GameNode>& nodes,
                  GameNode& out, std::string& err) const;

    /// 当前环（copy，供单测/诊断）；元素为 (hash, group)。
    std::vector<std::pair<uint64_t, int>> Ring() const;
    std::size_t                           RingSize() const;

    /// FNV-1a 64 位（跨平台确定性，供单测与 Go 侧复现）。
    static uint64_t Hash(const std::string& s);

private:
    int PickGroupLocked(uint64_t player_id) const;

    mutable std::mutex                    mutex_;
    std::vector<std::pair<uint64_t, int>> ring_; ///< 已排序的 (hash, group)
};

} // namespace gb
} // export
