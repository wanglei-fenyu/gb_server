#pragma once
// ============================================================================
// src/misc/player_picker.h — 首次登录的 game 选址（纯逻辑，无 IO）
//
// 两级决策：
//   1) 玩家 ID 一致性 hash 落到组（带虚拟节点，按组 weight 分配数量）
//   2) 组内按 load / capacity 比例挑最闲的健康 game 实例
// 确定性、可复现、可独立单测；不依赖 etcd / NATS / Redis。
// ============================================================================
#include "misc/runtime_config.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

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
};

class PlayerPicker
{
public:
    /// 依据 groups 与 virtual_nodes 构建 hash 环；stride 仅用于校验一致性。
    bool Init(const std::map<int, config::GroupDef>& groups, int virtual_nodes,
              std::string& err);
    void Clear();

    /// 玩家 ID → 组号；环为空返回 -1。
    int PickGroup(uint64_t player_id) const;

    /// 完整选址：先定组再挑组内最闲实例；无可用实例返回 false 并写 err。
    bool PickGame(uint64_t player_id, const std::vector<GameNode>& nodes,
                  GameNode& out, std::string& err) const;

    const std::vector<std::pair<uint64_t, int>>& Ring() const { return ring_; }
    std::size_t RingSize() const { return ring_.size(); }

    /// FNV-1a 64 位（跨平台确定性，供单测与 Go 侧复现）。
    static uint64_t Hash(const std::string& s);

private:
    std::vector<std::pair<uint64_t, int>> ring_; ///< 已排序的 (hash, group)
};

} // namespace gb
