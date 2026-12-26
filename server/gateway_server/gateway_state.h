#pragma once
// ============================================================================
// server/gateway_server/gateway_state.h — gate 的三块纯逻辑状态
//
//   SessionTable     已绑定玩家的客户端会话（含心跳活性）
//   PendingReplyTable 转发给 game 的消息 ↔ 原客户端会话的等待表
//   HeartbeatPolicy   协议层 ping/pong 的超时参数（config.yml heartbeat.client）
//
// 均无时钟/网络依赖：时间由调用方以毫秒传入，便于单测覆盖超时分支。
// ============================================================================
#include "network/io/session.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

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

private:
    std::map<uint64_t, ClientSession> sessions_;
};

struct PendingReply
{
    gb::SessionPtr client;
    uint64_t       client_sequence{0};
    int64_t        created_ms{0};
};

class PendingReplyTable
{
public:
    bool Add(uint64_t sequence, const gb::SessionPtr& client,
             uint64_t client_sequence, int64_t now_ms);
    /// 取出并移除；不存在返回 false。
    bool Take(uint64_t sequence, PendingReply& out);
    std::size_t Size() const { return pending_.size(); }
    /// 删除超时等待项，返回清理条数。
    std::size_t Expire(int64_t now_ms, int64_t ttl_ms);

private:
    std::map<uint64_t, PendingReply> pending_;
};

} // namespace gb::gateway
