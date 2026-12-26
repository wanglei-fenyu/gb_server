#pragma once
// ============================================================================
// server/game_server/game_state.h — game 服务的两块纯逻辑状态
//   PlayerTable：本实例持有的玩家（玩家数据只存在一台 game 的内存里）
//   GateSelector：从同组 gate 列表里轮询选一个地址
// 均无 IO 依赖，可独立单测。
// ============================================================================
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gb::game
{

struct GamePlayer
{
    uint64_t    player_id{0};
    std::string username;
    int         level{1};
    int64_t     exp{0};
    uint64_t    epoch{0};
    int         group{0};
    int         game_instance{0};
    std::string gate_addr;
};

class PlayerTable
{
public:
    /// 加入/覆盖玩家；拒绝旧 epoch，避免顶号后旧消息复活玩家。
    bool        Add(const GamePlayer& p, std::string& err);
    bool        Remove(uint64_t player_id);
    const GamePlayer* Find(uint64_t player_id) const;
    /// 消息是否来自本实例已加载的玩家（TCP 专线入口守卫）。
    bool        IsBound(uint64_t player_id) const { return Find(player_id) != nullptr; }
    std::size_t Size() const { return players_.size(); }
    void        Clear() { players_.clear(); }

private:
    std::map<uint64_t, GamePlayer> players_;
};

class GateSelector
{
public:
    /// 同组 gate 里轮询选一个；列表为空返回空串。
    std::string Select(const std::vector<std::string>& gates) const;
    std::size_t Cursor() const { return cursor_; }

private:
    mutable std::size_t cursor_{0};
};

} // namespace gb::game
