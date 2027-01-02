// ============================================================================
// gb.server.game.core : state — GamePlayer/PlayerTable/OfflineOutcome/GateSelector
// ============================================================================
module;
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
class PlayerLoginReq;
class PlayerLoginResp;
class PlayerLoadResp;
class ClientMessage;
class EchoMessage;
class RouteRequest;

export module gb.server.game.core : state;
import gb.middleware.etcd;
export {
// ============================================================================
// server/game/core/state/state.cppm — game 服务的两块纯逻辑状态
//   PlayerTable：本实例持有的玩家（玩家数据只存在一台 game 的内存里）
//   GateSelector：从同组 gate 列表里轮询选一个地址
// 均无 IO 依赖，可独立单测。
// ============================================================================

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
    /// 登录签发并随 PlayerLoginReq 带来的会话 token：客户端经 gate 转发的每条消息都会
    /// 携带 token，game 侧二次校验（与 gateway 独立），进入场景回包也下发同一 token。
    std::string token;
};

class PlayerTable
{
public:
    /// 加入/覆盖玩家；拒绝旧 epoch，避免顶号后旧消息复活玩家。
    bool        Add(const GamePlayer& p, std::string& err);
    bool        Remove(uint64_t player_id);
    /// 仅当当前记录的 epoch 与参数完全相等时移除并返回 true；记录不存在或 epoch 已变返回 false。
    /// 用于登录失败回滚：旧 epoch 的失败不得误删已被新 epoch 顶号覆盖的玩家。
    bool        RemoveIfEpoch(uint64_t player_id, uint64_t epoch);
    const GamePlayer* Find(uint64_t player_id) const;
    /// 消息是否来自本实例已加载的玩家（TCP 专线入口守卫）。
    bool        IsBound(uint64_t player_id) const { return Find(player_id) != nullptr; }
    /// 原子计数：允许负载汇总线程（仅读）跨分片读取，不需要锁。
    std::size_t Size() const { return size_.load(std::memory_order_relaxed); }
    void        Clear();

private:
    std::map<uint64_t, GamePlayer> players_;
    std::atomic<std::size_t>       size_{0};
};

/// 玩家离线移除结果（供 handler 记指标与日志）。
enum class OfflineOutcome
{
    Removed,    ///< 已在本片玩家表中并移除
    NotFound,   ///< 玩家不在此分片（可能已清理）
    StaleEpoch  ///< epoch 比当前玩家旧（顶号后旧连接的离线通知），忽略
};

/// 断线通知统一入口：校验 epoch 后把玩家移出 PlayerTable。
/// epoch == 0 表示通知方未携带 epoch，不做 epoch 比较。
OfflineOutcome RemovePlayerOnOffline(PlayerTable& players, uint64_t player_id, uint64_t epoch);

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
} // export
