// ============================================================================
// gb.server.gateway.core : session — ClientSession/HeartbeatPolicy/SessionTable/SessionDirectory/PendingReplyTable
//                           以及首包路由绑定（epoch/关闭检查）与回包来源校验
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <utility>

export module gb.server.gateway.core : session;
import gb.contracts;
import gb.net.io;
import :game_link;
export {
// ============================================================================
// server/gateway/core/session/session.cppm — gate 的三块纯逻辑状态
//
//   SessionTable     已绑定玩家的客户端会话（含心跳活性）
//   PendingReplyTable 转发给 game 的消息 ↔ 原客户端会话的等待表
//   HeartbeatPolicy   协议层 ping/pong 的超时参数（config.yml heartbeat.client）
//   SessionDirectory  会话 -> 所属逻辑 Worker 的跨线程索引（IO 线程断线回调按它派发）
//
// 均无时钟/网络依赖：时间由调用方以毫秒传入，便于单测覆盖超时分支。
// 会话关闭状态直接读取 gb::Session::is_closed()（原子状态，可在任意线程安全检查）。
// ============================================================================


namespace gb::gateway
{

/// 单调时钟毫秒（仅 IO 适配层使用；纯状态模块的时间一律由调用方传入）。
int64_t NowMs();

struct ClientSession
{
    uint64_t      player_id{0};
    int           group{0};
    int           game_instance{0};
    uint64_t      epoch{0};
    gb::SessionPtr session;
    /// 最近一次收到客户端消息（含 ping）的时间戳，毫秒。
    int64_t       last_active_ms{0};
    /// 该连接通过 db 校验的会话 token（首包校验通过后写入，后续消息须保持一致）。
    std::string   token;
    /// 连续未收到 ping 的次数（客户端心跳漏报计数）。
    int           miss_count{0};
    /// 最近一次向 db 复核会话有效性（session_verify）的时间；顶号后旧连接靠周期复核被踢。
    int64_t       last_verified_ms{0};
};

struct HeartbeatPolicy
{
    int interval_sec{10};
    int miss{3};
    int idle_timeout_sec{45};
    /// 已绑定会话向 db 复核 token 有效性的间隔（秒）；0=不主动复核（仅首包/消息 token 校验生效）。
    int verify_interval_sec{20};

    int64_t IdleTimeoutMs() const { return static_cast<int64_t>(idle_timeout_sec) * 1000; }
    int64_t IntervalMs() const { return static_cast<int64_t>(interval_sec) * 1000; }
};

/// 首包/重登路由绑定结果。
enum class RouteBindStatus
{
    Bound,         // 绑定成功；RouteBindOutcome::replaced 可能携带被顶替的旧绑定
    StaleEpoch,    // 回包 epoch 比当前绑定旧：过期回调，忽略（不覆盖当前绑定、不踢当前连接）
    SessionClosed, // 新会话在绑定前/绑定后已关闭：没有留下新绑定（原绑定尽量恢复）
    Invalid,       // 入参非法（player_id=0 或 session 为空）
};

struct RouteBindOutcome
{
    RouteBindStatus status{RouteBindStatus::Invalid};
    /// 仅 Bound 时可能非空：被新连接顶替的旧绑定，调用方负责清其等待项并关闭旧连接。
    std::optional<ClientSession> replaced;
};

class SessionTable
{
public:
    /// 绑定会话；player_id 为 0 或 session 为空时拒绝。已有绑定会被覆盖（顶号），
    /// 调用方应在绑定后关闭旧会话（旧连接不再持有该玩家的绑定）。
    bool Bind(const ClientSession& s, std::string& err);
    /// 首包/重登路由绑定（分片 Worker 线程调用）：
    ///   - 先比较 epoch：新 epoch 胜出，旧 epoch 的迟到回包返回 StaleEpoch（不覆盖、不踢当前连接）；
    ///     相等 epoch 视为同一次登录的重连，允许新连接顶替旧连接；
    ///   - 写入前后检查 session->is_closed()：已关闭的新会话不产生绑定；写入后才发现关闭时
    ///     回滚本次绑定并恢复仍存活的旧绑定（旧连接不会被踢）；
    ///   - 成功且确实顶替了另一个连接时，outcome.replaced 返回旧绑定；同一连接重绑不返回 replaced。
    RouteBindOutcome BindRoute(const ClientSession& s, std::string& err);
    /// 提交绑定后才发现新会话关闭时的回滚：仅当当前绑定仍是 expected_session 才处理；
    /// 有仍存活的旧绑定则恢复（写入 out 并返回 true），否则删除绑定并返回 false。
    bool RollbackRouteBind(uint64_t player_id, const gb::Session* expected_session,
                           const ClientSession* previous, ClientSession& out);
    bool Unbind(uint64_t player_id);
    bool UnbindBySession(const gb::SessionPtr& session);

    /// 取出并移除绑定（离线/断线清理用；不存在返回 false）。
    bool Take(uint64_t player_id, ClientSession& out);
    /// 按会话取出并移除绑定（TCP 连接关闭时不知道玩家 ID，用会话反查）。
    bool TakeBySession(const gb::SessionPtr& session, ClientSession& out);

    const ClientSession* Find(uint64_t player_id) const;
    /// 按连接反查绑定会话（mail/chat 等无 player_id 消息鉴权用；未绑定返回 nullptr）。
    const ClientSession* FindBySession(const gb::SessionPtr& session) const;
    bool                 IsBound(uint64_t player_id) const { return Find(player_id) != nullptr; }
    std::size_t          Size() const { return sessions_.size(); }
    void                 Clear() { sessions_.clear(); }

    /// 收到 ping/pong/业务消息时刷新活性并清零漏报计数。
    bool Touch(uint64_t player_id, int64_t now_ms);
    /// 逐个累计漏报，返回应踢掉的 player_id 列表（不直接删，交由 IO 层关连接）。
    std::vector<uint64_t> TickMiss(int64_t now_ms, const HeartbeatPolicy& policy);
    /// 返回 idle 超时的 player_id 列表并删除。
    std::vector<uint64_t> Expire(int64_t now_ms, const HeartbeatPolicy& policy);

    /// 与 TickMiss/Expire 同样的判定，但返回被移除的完整会话信息（离线通知要用到
    /// game_instance / epoch / session），用于踢线并通知 game/scene。
    std::vector<ClientSession> TakeMissed(int64_t now_ms, const HeartbeatPolicy& policy);
    std::vector<ClientSession> TakeExpired(int64_t now_ms, const HeartbeatPolicy& policy);
    /// 周期复核：返回超过 interval_ms 未向 db 验证的已绑定会话快照（调用方需在 Worker 线程使用）。
    std::vector<ClientSession> CollectStaleVerifications(int64_t now_ms, int64_t interval_ms) const;
    /// 仅当 session 仍是该玩家的当前绑定时，刷新 last_verified_ms（避免旧会话/已踢连接改到新会话）。
    bool MarkVerified(uint64_t player_id, const gb::Session* session, int64_t now_ms);

private:
    std::map<uint64_t, ClientSession> sessions_;
};

/// 会话 -> 所属逻辑 Worker 的索引：
///   - 会话绑定/解绑发生在分片 Worker 线程，TCP 关闭回调发生在 IO 线程；
///   - 只存路由信息（会话裸指针 + Worker 下标），不持有会话（生命周期由连接持有）。
/// 所有方法内部加锁，供 IO 线程与 Worker 线程并发调用。
class SessionDirectory
{
public:
    /// 登记玩家的当前会话归属；同一玩家重绑（顶号）会替换旧会话条目。
    void Bind(uint64_t player_id, const gb::Session* session, size_t worker_index);
    /// 按玩家解绑（不影响已被替换的新会话）。
    void Unbind(uint64_t player_id);
    /// 仅当该会话仍是当前绑定项时才移除（避免旧连接离线误删顶号后的新会话）。
    void UnbindBySession(const gb::Session* session);
    /// IO 线程关闭会话时调用：取出该会话的路由信息并移除（未登记返回 false）。
    bool TakeBySession(const gb::Session* session, uint64_t& player_id, size_t& worker_index);
    size_t Size() const;

private:
    struct Entry
    {
        uint64_t player_id{0};
        size_t   worker_index{0};
    };
    mutable std::mutex mutex_;
    std::unordered_map<const gb::Session*, Entry>       by_session_;
    std::unordered_map<uint64_t, const gb::Session*>    by_player_;
};

/// 提交一次通过校验的首包路由绑定（分片 Worker 线程调用）：同步更新 SessionTable 与
/// SessionDirectory；若新会话在提交期间关闭，只回滚本次会话的绑定并恢复原绑定（不踢旧连接）。
/// 返回 Bound 时 outcome.replaced 为被顶替的旧绑定，调用方负责清其等待项并关闭旧连接。
RouteBindOutcome CommitRouteBind(const ClientSession& cs,
                                 SessionTable& sessions,
                                 SessionDirectory* directory,
                                 size_t worker_index,
                                 std::string& err);

struct PendingReply
{
    uint64_t       player_id{0};
    gb::SessionPtr client;
    uint64_t       client_sequence{0};
    /// 转发目标 game 实例：回包必须来自同一条 game 专线，防止地址横跳/串线时错投。
    int            game_instance{0};
    int64_t        created_ms{0};
};

enum class PendingTakeStatus
{
    Taken,        // 来源匹配，已消费等待项
    NotFound,     // 没有该 (player_id, sequence) 的等待项
    GameMismatch, // 来源 game 与等待项记录不一致：不消费，等待正确来源回包
};

struct PendingTakeResult
{
    PendingTakeStatus status{PendingTakeStatus::NotFound};
    /// GameMismatch 时为目标等待项记录的 game 实例；其他状态为 0。
    int expected_game_instance{0};
};

/// 等待表按 (player_id, sequence) 复合键索引：不同客户端的 sequence 空间相互独立，
/// 仅用 sequence 做键会导致多个玩家同序号时互相覆盖、echo 串包。
/// 每项同时记录目标 game_instance，回包到达时校验来源链路与绑定关系一致。
class PendingReplyTable
{
public:
    bool Add(uint64_t player_id, uint64_t sequence, const gb::SessionPtr& client,
             uint64_t client_sequence, int game_instance, int64_t now_ms);
    /// 取出并移除；不存在返回 false。
    bool Take(uint64_t player_id, uint64_t sequence, PendingReply& out);
    /// 仅当来源 game 实例与等待项记录一致时才取出；不一致时保留等待项并返回 GameMismatch，
    /// 让正确 game 实例的回包仍能匹配。校验在取出前完成，不会因来源错误丢掉等待项。
    PendingTakeResult TakeFromGame(uint64_t player_id, uint64_t sequence, int from_game_instance,
                                   PendingReply& out);
    std::size_t Size() const { return pending_.size(); }
    /// 删除属于指定连接的全部等待项（顶号/断线时清理，避免旧回包或新序号与旧等待项串线）。
    std::size_t PurgeBySession(const gb::SessionPtr& client);
    /// 删除超时等待项，返回清理条数。
    std::size_t Expire(int64_t now_ms, int64_t ttl_ms);

private:
    using Key = std::pair<uint64_t, uint64_t>; // (player_id, sequence)
    std::map<Key, PendingReply> pending_;
};

} // namespace gb::gateway
} // export
