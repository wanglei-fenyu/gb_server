// ============================================================================
// gb.server.scene.core : scene — ScenePlayer/SceneInstance/SceneShard
// ============================================================================
module;
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <cstddef>

export module gb.server.scene.core : scene;
import gb.net.io;
import gb.runtime.worker;
export {
// ============================================================================
// server/scene_server/scene_shard.h — scene 单个逻辑 Worker 的分片状态（纯逻辑）
//
// 场景片是聚合根：一张片固定归属一个 Worker，归属由 SliceWorkerTable
// （slice_id -> worker 的进程内全局映射表）决定，首次进入时确定性登记、之后查表。
// 同片的所有玩家都在同一个 Worker 线程里，视野/广播/交互不需要加锁。
//
// 本类不含任何选址公式：片的 Owner Worker 一律由 SliceWorkerTable 查得后传入，
// 运行期只用 OwnsWorker(worker_index) 校验线程归属。选址策略（含首次登记）
// 的唯一入口是 SliceWorkerTable::Pick，替换策略只改那一处。
//
// 玩家归属不走 uid 取模，而是搬完家后绑定到「片 Owner Worker」：
//   Router(Stateful) 的 entity_route_table_ 记录 player_id -> owner worker。
// 本文件只做状态变更与归属计算，不碰网络/路由表，方便单测。
// ============================================================================


namespace gb::scene
{

/// SceneClientMessage.op 取值（与 resource/proto/msg.proto 注释一致）
inline constexpr uint32_t kSceneOpEnter  = 0; // 进入/切换场景
inline constexpr uint32_t kSceneOpLeave  = 1; // 离开当前场景
inline constexpr uint32_t kSceneOpAction = 2; // 场景内动作（广播给同场景玩家）

struct ScenePlayer
{
    uint64_t        player_id{0};
    gb::SessionPtr  session;      ///< 最近一次进入/发消息时的连接（下发给该玩家用）
    int64_t         entered_ms{0};
};

struct SceneInstance
{
    uint64_t        scene_id{0};
    int64_t         created_ms{0};
    int64_t         last_active_ms{0};
    std::unordered_map<uint64_t, ScenePlayer> players; // player_id -> 玩家会话
};

class SceneShard
{
public:
    SceneShard(size_t shard_index, size_t shard_count);

    size_t ShardIndex() const { return shard_index_; }
    size_t ShardCount() const { return shard_count_; }

    /// 运行期归属判断：传入 SliceWorkerTable 查出的 Worker 下标。
    bool OwnsWorker(uint32_t worker_index) const;

    /// 以下方法只允许在所属 Worker 线程调用。
    /// 进入/切换场景：同片内先从旧场景移除再加入新场景；
    /// 返回之前的场景 ID（0 表示之前不在任何场景）。
    uint64_t Enter(uint64_t player_id, uint64_t scene_id,
                   const gb::SessionPtr& session, int64_t now_ms);

    /// 离开当前场景；返回是否确实在场景中。
    /// removed_session 输出离开前持有的直连会话（可为空；由调用方异步关闭）。
    bool Leave(uint64_t player_id, uint64_t* left_scene_id = nullptr,
               gb::SessionPtr* removed_session = nullptr);

    /// 强制移出玩家（gate 检测到断线时用）：移出当前场景并回收空场景；
    /// 返回玩家之前是否在场景中。removed_session 输出被移出玩家的直连会话
    /// （可为空；由调用方异步关闭，断线后不再保留 KCP 会话）。
    bool EvictPlayer(uint64_t player_id, uint64_t* removed_scene_id = nullptr,
                     gb::SessionPtr* removed_session = nullptr);

    /// 按直连会话反查当前托管该会话的玩家（会话断开/关闭时清理用）。
    /// 找不到返回 0。
    uint64_t FindPlayerBySession(const gb::Session* session) const;

    uint64_t SceneOf(uint64_t player_id) const;
    bool     InScene(uint64_t player_id, uint64_t scene_id) const;
    bool     HasPlayer(uint64_t player_id) const;

    /// 刷新玩家下行连接（仅场景内玩家有效）。
    bool SetSession(uint64_t player_id, const gb::SessionPtr& session);

    SceneInstance*       FindScene(uint64_t scene_id);
    const SceneInstance* FindScene(uint64_t scene_id) const;

    /// 遍历场景内所有玩家（场景内广播）；fn 在调用线程执行，须快速返回。
    void ForEachPlayerInScene(
        uint64_t scene_id,
        const std::function<void(uint64_t player_id, const gb::SessionPtr& session)>& fn) const;

    /// 空场景回收：仅当场景存在且无玩家时删除。
    bool DestroySceneIfEmpty(uint64_t scene_id);

    size_t SceneCount() const { return scenes_.size(); }
    size_t PlayerCount() const { return player_scene_.size(); }

    void Clear();

private:
    bool RemovePlayerFromCurrentScene(uint64_t player_id, uint64_t* old_scene_id,
                                      gb::SessionPtr* old_session = nullptr);

    size_t shard_index_{0};
    size_t shard_count_{1};
    std::unordered_map<uint64_t, SceneInstance> scenes_;
    std::unordered_map<uint64_t, uint64_t>      player_scene_; // player_id -> scene_id
};

} // namespace gb::scene
} // export
