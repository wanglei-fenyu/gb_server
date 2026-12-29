// ============================================================================
// gb.server.gateway.core — 头文件合并模块（S8）
// 源：server/gateway_server/game_link_table.h, server/gateway_server/gateway_route.h, server/gateway_server/gateway_state.h
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

export module gb.server.gateway.core;
export import gb.contracts;
export import gb.net.io;
export {
// ============================================================================
// server/gateway_server/game_link_table.h — 链路表差异计算（纯逻辑，可单测）
//
// 输入当前链路表与 etcd 发现到的期望列表（instance + tcp_addr），输出：
//   added     新增的 game（需要 Connect）
//   changed   同实例但地址变化（需要先断旧连接再 Connect 新地址）
//   removed   已下线的 game（需要断开旧连接）
// 不碰网络 / 配置 / etcd，方便直接单测发现事件带来的增删改。
// ============================================================================

namespace gb::gateway
{

struct GameLink
{
    int         instance{0};
    std::string addr;
    uint64_t    key{0};
};

struct GameLinkChanges
{
    std::vector<GameLink> added;
    std::vector<GameLink> changed;
    std::vector<GameLink> removed;
};

/// 期望表里 instance <= 0 或 addr 为空的项直接忽略；同实例重复出现时后者覆盖前者。
inline GameLinkChanges DiffGameLinks(const std::vector<GameLink>& current,
                                     const std::vector<GameLink>& desired)
{
    std::map<int, const GameLink*> desired_by_instance;
    for (const auto& link : desired)
    {
        if (link.instance <= 0 || link.addr.empty())
            continue;
        desired_by_instance[link.instance] = &link;
    }

    std::map<int, const GameLink*> current_by_instance;
    for (const auto& link : current)
    {
        if (link.instance > 0)
            current_by_instance[link.instance] = &link;
    }

    GameLinkChanges changes;
    for (const auto& [instance, want] : desired_by_instance)
    {
        const auto it = current_by_instance.find(instance);
        if (it == current_by_instance.end())
            changes.added.push_back(*want);
        else if (it->second->addr != want->addr)
            changes.changed.push_back(*want);
    }
    for (const auto& link : current)
    {
        if (link.instance > 0 &&
            desired_by_instance.find(link.instance) == desired_by_instance.end())
            changes.removed.push_back(link);
    }
    return changes;
}

} // namespace gb::gateway

// ============================================================================
// server/gateway_server/gateway_route.h — gate 转发决策（纯逻辑，无 IO）
//
// 三层判定，顺序固定（对应整体方案）：
//   ① 黑名单：命中直接丢（优先级最高，protected 由 MessageCatalog 保证拉黑不了）
//   ② 按编号查清单：MessageCatalog::Find(type) 得到 transport/app/subject/group_scoped
//      （message_ids.yml 是唯一事实源，不再有 config.yml 的 message_routes 第二份表）
//   ③ 会话绑定 / 同组校验：TCP 专线段必须先绑定玩家，且只能走同组 game
//
// 决策结果只是一个结构体，怎么发（TCP 专线 / NATS / 本地回包）由适配层决定，
// 因此这里可以完整单测所有分支，不需要网络。
// ============================================================================


namespace gb::gateway
{

enum class ForwardKind
{
    Drop,     ///< 拒绝（黑名单 / 未登记 / 未绑定 / 配置错误）
    Local,    ///< 进程内段（0..3），gate 自己处理，例如心跳
    TcpGame,  ///< 同组 game 的 TCP 专线（gate 唯一的 TCP 出向链路）
    Nats,     ///< Go 服务的 NATS 旁路
};

const char* ForwardKindName(ForwardKind kind);

struct ForwardDecision
{
    ForwardKind kind{ForwardKind::Drop};
    std::string reason;        ///< 决策说明（日志 / 指标标签）
    int         segment{0};
    int         app_type{0};
    std::string subject;       ///< Nats 时的目标 subject
    bool        group_scoped{false};

    bool Accepted() const { return kind != ForwardKind::Drop; }
};

class ForwardRouter
{
public:
    /// catalog 为 message_ids.yml 视图（已 ApplyBlacklist），同时是段位路由的唯一事实源；
    /// app_type_by_name 来自 config.yml 的 service_types，把清单里的 app 名换成 APP_TYPE 数字。
    ForwardRouter(std::shared_ptr<gb::net::MessageCatalog> catalog,
                  std::map<std::string, int> app_type_by_name);

    /// @param bound 客户端会话是否已绑定玩家（花名册校验通过）
    ForwardDecision Decide(uint32_t type, bool bound) const;

    static bool IsInternalSegment(int segment) { return segment >= 0 && segment < 4; }

private:
    int AppTypeOf(const std::string& name) const;

    std::shared_ptr<gb::net::MessageCatalog> catalog_;
    std::map<std::string, int>               app_type_by_name_;
};

} // namespace gb::gateway

// ============================================================================
// server/gateway_server/gateway_state.h — gate 的三块纯逻辑状态
//
//   SessionTable     已绑定玩家的客户端会话（含心跳活性）
//   PendingReplyTable 转发给 game 的消息 ↔ 原客户端会话的等待表
//   HeartbeatPolicy   协议层 ping/pong 的超时参数（config.yml heartbeat.client）
//   SessionDirectory  会话 -> 所属逻辑 Worker 的跨线程索引（IO 线程断线回调按它派发）
//
// 均无时钟/网络依赖：时间由调用方以毫秒传入，便于单测覆盖超时分支。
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
    /// 连续未收到 ping 的次数（客户端心跳漏报计数）。
    int           miss_count{0};
};

struct HeartbeatPolicy
{
    int interval_sec{10};
    int miss{3};
    int idle_timeout_sec{45};

    int64_t IdleTimeoutMs() const { return static_cast<int64_t>(idle_timeout_sec) * 1000; }
    int64_t IntervalMs() const { return static_cast<int64_t>(interval_sec) * 1000; }
};

class SessionTable
{
public:
    /// 绑定会话；player_id 为 0 或 session 为空时拒绝。已有绑定会被覆盖（顶号）。
    bool Bind(const ClientSession& s, std::string& err);
    bool Unbind(uint64_t player_id);
    bool UnbindBySession(const gb::SessionPtr& session);

    /// 取出并移除绑定（离线/断线清理用；不存在返回 false）。
    bool Take(uint64_t player_id, ClientSession& out);
    /// 按会话取出并移除绑定（TCP 连接关闭时不知道玩家 ID，用会话反查）。
    bool TakeBySession(const gb::SessionPtr& session, ClientSession& out);

    const ClientSession* Find(uint64_t player_id) const;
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

struct PendingReply
{
    uint64_t       player_id{0};
    gb::SessionPtr client;
    uint64_t       client_sequence{0};
    /// 转发目标 game 实例：回包必须来自同一条 game 专线，防止地址横跳/串线时错投。
    int            game_instance{0};
    int64_t        created_ms{0};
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
    std::size_t Size() const { return pending_.size(); }
    /// 删除超时等待项，返回清理条数。
    std::size_t Expire(int64_t now_ms, int64_t ttl_ms);

private:
    using Key = std::pair<uint64_t, uint64_t>; // (player_id, sequence)
    std::map<Key, PendingReply> pending_;
};

} // namespace gb::gateway
} // export
