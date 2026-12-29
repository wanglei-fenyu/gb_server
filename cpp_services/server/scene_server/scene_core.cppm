// ============================================================================
// gb.server.scene.core — 头文件合并模块（S8）
// 源：server/scene_server/scene_shard.h, server/scene_server/slice_worker_table.h
// ============================================================================
module;
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <cstddef>
#include <mutex>

export module gb.server.scene.core;
export import gb.net.io;
export import gb.runtime.worker;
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
    bool Leave(uint64_t player_id, uint64_t* left_scene_id = nullptr);

    /// 强制移出玩家（gate 检测到断线时用）：移出当前场景并回收空场景；
    /// 返回玩家之前是否在场景中。
    bool EvictPlayer(uint64_t player_id, uint64_t* removed_scene_id = nullptr);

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
    bool RemovePlayerFromCurrentScene(uint64_t player_id, uint64_t* old_scene_id);

    size_t shard_index_{0};
    size_t shard_count_{1};
    std::unordered_map<uint64_t, SceneInstance> scenes_;
    std::unordered_map<uint64_t, uint64_t>      player_scene_; // player_id -> scene_id
};

} // namespace gb::scene

// ============================================================================
// server/scene_server/slice_worker_table.h — 场景片 ID → Worker 的全局映射表
//
// scene 进程专属业务状态：只编进 scene_server（tests 显式链接做单测），
// 不属于 common 的公共通用层 / 中间件接入层。
//
// 两层归属，职责严格分开（与 worker/sharding.h 的「线程槽位 shard」也区分）：
//   ① 实例层（跨进程全局）：Redis hash <cluster>:slices 的 field slice_id → scene 实例 + KCP 地址，
//      由 game 查表后把直连地址下发给客户端（见 middleware/redis/slice_directory.h、
//      db 的 scene_store（Redis hash <cluster>:slices）；片到 scene 实例的归属也存在那里。
//   ② Worker 层（scene 进程内全局）：slice_id → worker_index，就是本表。
//      客户端直连到某台 scene 后，进程内所有逻辑 Worker 共享这张表，
//      决定该片托管在哪个 Worker 上，供实体路由使用。
//
// 生命周期与「搬家」流程：
//   - 客户端直连后第一次进入场景片会携带 slice_id；AllowUnboundTypes 让首包
//     hash 兜底落到任意 Worker，处理器 Resolve(slice_id) 查表（未登记则由
//     Pick 的选址策略确定性登记，并发登记结果一致）。
//   - 目标 Worker 把玩家加入片内状态（搬家），绑定生效后由 Router 的
//     SubmitBindSingle(player_id, worker) 注册玩家实体路由表（player_id → worker）。
//   - 之后该玩家所有消息由 Router(Stateful) 查实体路由表直达片的 Owner Worker。
//   - 玩家离线：SubmitUnbind(player_id) 删除实体路由表项；本表不清玩家绑定，
//     片归属默认保留，避免后续玩家进同一片时片在 Worker 间漂移。
//     要迁移扩容须显式 Rebind / Release。
//
// 纯逻辑 + 互斥保护，不碰网络 / etcd / Router，可独立单测。
// ============================================================================

namespace gb
{

class SliceWorkerTable
{
public:
    /// scene 进程级单例：所有逻辑 Worker 看到同一份片归属。
    static SliceWorkerTable& Instance();

    /// 用当前进程的 Normal Worker 数初始化（SceneApp::OnServerInit 调一次）。
    /// 重复调用会清空已有映射，按新拓扑重新登记。
    void   Init(size_t worker_count);
    size_t WorkerCount() const;

    /// 查/登记片归属，返回 Worker 下标 1..N；worker_count == 0 返回 0（主线程），
    /// slice_id == 0（无效片）返回 0。已登记则直接返回表里的值，不重新取模。
    uint32_t Resolve(uint64_t slice_id);

    /// 只查不登记；0 表示未登记或无效。
    uint32_t Lookup(uint64_t slice_id) const;

    /// 显式改绑（片迁移 / 负载再平衡）；worker_index 必须在 1..worker_count 内。
    bool Rebind(uint64_t slice_id, uint32_t worker_index);

    /// 显式释放片归属（片彻底销毁时用）；返回是否确有登记。
    bool Release(uint64_t slice_id);

    size_t Size() const;
    void   Clear();

private:
    /// 全进程唯一的片选址入口（当前为确定性取模，与 ShardWorkerIndex 一致）。
    /// 替换选址策略（如按负载选最闲 Worker）只改这里；SceneShard 不含选址公式，
    /// 运行期一律以本表查出的 worker_index 为准，避免两处口径分叉。
    static uint32_t Pick(uint64_t slice_id, size_t worker_count);

    mutable std::mutex                        mutex_;
    std::unordered_map<uint64_t, uint32_t>    routes_;
    size_t                                    worker_count_{0};
};

} // namespace gb
} // export
