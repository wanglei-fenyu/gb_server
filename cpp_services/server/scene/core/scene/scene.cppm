// ============================================================================
// gb.server.scene.core : scene — ScenePlayer/SceneInstance/SceneShard
// ============================================================================
module;
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <cstddef>
#include <vector>

export module gb.server.scene.core : scene;
import gb.base.security;
import gb.net.io;
import gb.runtime.worker;
export {
// ============================================================================
// server/scene/core/scene/scene.cppm — scene 单个逻辑 Worker 的分片状态（纯逻辑）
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
//
// 同文件还包含两个进程级进入/认证辅助状态（供 app/handlers 使用）：
//   - SceneAuthCache：直连会话的 token/epoch/generation 认证缓存；
//   - SceneEnterTable：玩家进入/切图的代次与目标 Owner Worker 仲裁表。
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
    gb::SessionPtr  session;         ///< 最近一次进入/发消息时的连接（下发给该玩家用）
    uint64_t        epoch{0};         ///< 登录路由代次（0=未知，如跨实例切图尚未认证）；离线通知按它校验
    uint64_t        enter_generation{0}; ///< 进入代次（SceneEnterTable），用于识别并清理过期副本
    int64_t         entered_ms{0};
    int64_t         last_active_ms{0}; ///< 最近一次收到客户端消息（含场景心跳 ping）的时间，毫秒
    int             miss_count{0};     ///< 连续未收到场景心跳的次数
};

struct SceneInstance
{
    uint64_t        scene_id{0};
    int64_t         created_ms{0};
    int64_t         last_active_ms{0};
    std::unordered_map<uint64_t, ScenePlayer> players; // player_id -> 玩家会话
};

/// 场景直连（KCP）心跳策略，参数来自 config.yml heartbeat.client。
/// 语义与 gateway 的 HeartbeatPolicy 一致：超过 interval 未活跃记一次漏报，
/// 连续 miss 次漏报判定掉线；超过 idle_timeout 无任何活跃判定空闲超时。
struct SceneHeartbeatPolicy
{
    int interval_sec{10};
    int miss{3};
    int idle_timeout_sec{45};

    int64_t IntervalMs() const { return static_cast<int64_t>(interval_sec) * 1000; }
    int64_t IdleTimeoutMs() const { return static_cast<int64_t>(idle_timeout_sec) * 1000; }
};

/// 心跳超时被移出场景片的玩家（调用方据此解绑实体路由、发布场景位置删除并关闭会话）。
struct SceneTimeoutPlayer
{
    uint64_t       player_id{0};
    uint64_t       scene_id{0};
    gb::SessionPtr session;
    uint64_t       epoch{0};
    uint64_t       enter_generation{0};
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
    /// epoch 为登录路由代次（0=未知）；enter_generation 为本次进入在 SceneEnterTable 的代次。
    uint64_t Enter(uint64_t player_id, uint64_t scene_id,
                   const gb::SessionPtr& session, int64_t now_ms,
                   uint64_t epoch, uint64_t enter_generation = 0);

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

    /// 刷新玩家活跃（收到场景内消息或心跳 ping 时）并清零漏报计数。
    /// session 非空时必须与玩家当前会话一致，避免旧连接给新会话续命；
    /// 玩家初始会话为空（跨实例切图进入）时顺手补上。返回是否刷新成功。
    bool TouchPlayer(uint64_t player_id, const gb::SessionPtr& session, int64_t now_ms);

    /// 心跳漏报检测：逐个累计漏报，把达到阈值的玩家移出场景片并返回（含会话，用于关闭）；
    /// 空场景一并回收。
    std::vector<SceneTimeoutPlayer> TakeHeartbeatMissed(int64_t now_ms,
                                                        const SceneHeartbeatPolicy& policy);

    /// 空闲超时检测：把超过 idle_timeout 无任何活跃的玩家移出场景片并返回；空场景一并回收。
    std::vector<SceneTimeoutPlayer> TakeIdleExpired(int64_t now_ms,
                                                    const SceneHeartbeatPolicy& policy);

    uint64_t SceneOf(uint64_t player_id) const;
    bool     InScene(uint64_t player_id, uint64_t scene_id) const;
    bool     HasPlayer(uint64_t player_id) const;

    /// 玩家当前登录 epoch（不在场景返回 0；0 也可能表示跨实例切图进入、尚未认证）。
    uint64_t EpochOf(uint64_t player_id) const;

    /// 玩家当前进入代次（不在场景返回 0）。
    uint64_t EnterGenerationOf(uint64_t player_id) const;

    /// 玩家当前记录的下行连接（不在场景返回空）。
    gb::SessionPtr SessionOf(uint64_t player_id) const;

    /// 校验并（仅当尚未记录 epoch 时）采用本次认证的 epoch：
    ///   - 玩家不在场景 → false；
    ///   - 已记录非 0 epoch → 必须与 epoch 完全一致；
    ///   - 已记录 0（跨实例切图进入、尚未认证）→ 写入本次认证的 epoch 并返回 true。
    /// 用于心跳/动作等后续消息，把首包认证的权威 epoch 补到 switch-enter 的玩家上。
    bool MatchesOrAdoptEpoch(uint64_t player_id, uint64_t epoch);

    /// 离线通知是否应驱逐该玩家：玩家在场，且通知 epoch 非 0 并与玩家登录 epoch 完全一致。
    /// 旧 gateway 的迟到通知（旧 epoch 或 epoch==0）以及尚未认证的 switch-enter 玩家都返回 false。
    bool MatchesOfflineEpoch(uint64_t player_id, uint64_t notify_epoch) const;

    /// 移除同一玩家的过期副本：仅当该片保存的进入代次早于 current_generation 时移出；
    /// 只清本地成员，不发布场景位置删除、不关闭会话（由新的 Owner 接管）。
    /// removed_session 输出被移出副本持有的直连会话（可为空），由调用方决定是否关闭旧会话。
    bool EvictStaleCopy(uint64_t player_id, uint64_t current_generation,
                        uint64_t* removed_scene_id = nullptr,
                        gb::SessionPtr* removed_session = nullptr);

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
    ScenePlayer*       FindPlayer(uint64_t player_id);
    const ScenePlayer* FindPlayer(uint64_t player_id) const;

    size_t shard_index_{0};
    size_t shard_count_{1};
    std::unordered_map<uint64_t, SceneInstance> scenes_;
    std::unordered_map<uint64_t, uint64_t>      player_scene_; // player_id -> scene_id
};

// ============================================================================
// SceneAuthCache — 直连会话认证缓存（进程级、多 Worker 共享）
//
// 按 KCP 会话对象分片加锁：
//   - 首包携带登录 token 向 db 校验（格式 + Redis 会话 + 顶号/登出/过期 + 归属玩家）；
//   - 校验通过后记录 session -> (player_id, token, epoch)，后续消息只比对缓存与 token；
//   - 每次校验尝试分配单调递增的 generation；Commit/Fail 必须带 generation 且条目仍在，
//     因此 Erase/Close/重试之后迟到的旧回调无法提交、覆盖新 epoch 或删除新条目；
//   - 会话已关闭（is_closed）时 IsAuthed/BeginVerify/Commit 都拒绝，关闭后不再分发消息；
//   - epoch 来自 db SessionVerifyResp，是 scene 侧权威登录代次；0 表示 db 未给出（兼容）。
// ============================================================================
class SceneAuthCache
{
public:
    static SceneAuthCache& Instance();

    /// 已认证且 token 一致（check_token=true）或仅校验会话归属（心跳等无 token 消息）。
    /// out_epoch 非空时输出首包认证写入的登录 epoch。会话已关闭/条目不存在返回 false。
    bool IsAuthed(const gb::SessionPtr& session, uint64_t player_id,
                  std::string_view token, bool check_token,
                  uint64_t* out_epoch = nullptr);

    /// 标记该会话正在校验（防同一连接并发首包重复请求 db），返回本次校验代次；
    /// 0 表示拒绝（会话已关闭，或已有未超时的在途校验）。
    uint64_t BeginVerify(const gb::SessionPtr& session, uint64_t player_id);

    /// 用 db 校验结果提交认证：只有会话仍打开、条目仍在、代次匹配且仍处于 pending 时成功。
    /// 返回 false 表示回调已过期（会话关闭/条目被 Erase/被新重试替换），调用方不得再分发消息。
    bool Commit(const gb::SessionPtr& session, uint64_t player_id,
                const std::string& token, uint64_t epoch, uint64_t generation);

    /// 本次校验失败：仅当会话仍打开、条目仍在、代次匹配且处于 pending 时删除条目。
    /// 返回 false 表示过期回调，不得误删后来的重试或关闭会话。
    bool Fail(const gb::SessionPtr& session, uint64_t generation);

    /// 会话关闭：删除条目（不持有 SessionPtr 所有权）。
    void Erase(const gb::Session* session);

    /// 清理已关闭/已析构会话与超过 TTL 的已认证条目。
    void Prune(int64_t now_ms);

private:
    static constexpr size_t  kShardCount        = 64;
    static constexpr int64_t kPendingTimeoutMs  = 5000;
    static constexpr int64_t kEntryTtlMs        = 3600 * 1000;

    struct Entry
    {
        std::weak_ptr<gb::Session> session;
        uint64_t                   player_id{0};
        std::string                token;
        uint64_t                   epoch{0};
        uint64_t                   generation{0};
        bool                       pending{false};
        int64_t                    pending_ms{0};
        int64_t                    verified_ms{0};
        int64_t                    touched_ms{0};
    };

    struct Shard
    {
        std::mutex                                    mutex;
        std::unordered_map<const gb::Session*, Entry> entries;
    };

    Shard& ShardFor(const gb::Session* session);

    std::array<Shard, kShardCount> shards_;
    std::atomic<uint64_t>          next_generation_{0};
};

// ============================================================================
// SceneEnterTable — 玩家进入/切图的代次与目标 Worker 仲裁（进程级、多 Worker 共享）
//
// 只在 enter/switch/leave/offline 路径使用（不在场景动作热路径）：
//   - 每次 enter/switch-enter 到达时 Begin 分配单调递增代次，并记录目标片 Owner Worker；
//   - 目标 Worker 在 RunIfCurrent 内完成分片 Enter 与实体路由绑定提交：同一玩家的
//     并发 enter 被串行化，只有最新代次能写入分片，路由绑定的提交顺序也与代次一致；
//   - 旧代次的 PerformEnter 直接丢弃，旧分片的残留副本由新 Owner 按代次清理
//     （SceneShard::EvictStaleCopy），因此不会出现两个分片同时持有玩家；
//   - 票据记录 epoch（0=未知，如跨实例切图请求没有 token）；已记录非 0 epoch 时，
//     低 epoch 的迟到 enter 返回无效票据，不覆盖新登录的玩家。
// ============================================================================
class SceneEnterTable
{
public:
    struct Ticket
    {
        uint64_t player_id{0};
        uint64_t generation{0};      ///< 0 表示票据无效（旧 epoch 的迟到请求）
        uint32_t owner_worker{0};    ///< 本次进入的目标片 Owner Worker（1..N）
        uint64_t epoch{0};           ///< 生效的登录路由代次；0=未知
        uint32_t previous_worker{0}; ///< 登记前记录的目标 Worker（0=无），用于清理旧分片副本
    };

    static SceneEnterTable& Instance();

    /// 登记一次进入/切图：同一玩家以后到达的请求为最新代次并返回有效票据。
    /// epoch==0（未知）沿用该玩家已记录的 epoch；已记录非 0 epoch 且本次 epoch 更低时，
    /// 视为旧登录的迟到请求，返回 generation==0 的无效票据。
    Ticket Begin(uint64_t player_id, uint32_t owner_worker, uint64_t epoch);

    /// 票据是否仍是该玩家最新的进入请求（代次与目标 Worker 都一致）。
    bool IsCurrent(const Ticket& ticket) const;

    /// 仅当票据仍为最新代次时执行 fn（同一玩家的 enter 在此串行）。
    /// fn 内完成分片 Enter 与 SubmitBindSingle 提交，保证只有最新代次能进入、绑定提交顺序与代次一致。
    /// 返回 false 表示票据已过期、fn 未执行。
    bool RunIfCurrent(const Ticket& ticket, const std::function<void()>& fn);

    /// 结束一次进入：仅当玩家最新记录仍是该代次时清除；过期代次不会清掉新的进入记录。
    bool EndIfCurrent(uint64_t player_id, uint64_t generation);

    /// 当前记录代次（0=无记录）；用于测试/诊断。
    uint64_t CurrentGeneration(uint64_t player_id) const;
    /// 当前记录的目标 Worker（0=无记录）；用于测试/诊断。
    uint32_t CurrentOwner(uint64_t player_id) const;

    size_t Size() const;
    void   Clear();

private:
    struct Entry
    {
        uint64_t generation{0};
        uint32_t owner_worker{0};
        uint64_t epoch{0};
    };

    mutable std::mutex                  mutex_;
    uint64_t                            next_generation_{0};
    std::unordered_map<uint64_t, Entry> entries_;
};

} // namespace gb::scene
} // export
