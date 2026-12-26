#include "gateway_state.h"

#include <chrono>

namespace gb::gateway
{

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool SessionTable::Bind(const ClientSession& s, std::string& err)
{
    if (s.player_id == 0 || !s.session)
    {
        err = "session_table: 会话字段非法";
        return false;
    }
    sessions_[s.player_id] = s;
    return true;
}

bool SessionTable::Unbind(uint64_t player_id)
{
    return sessions_.erase(player_id) > 0;
}

bool SessionTable::UnbindBySession(const gb::SessionPtr& session)
{
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it)
    {
        if (it->second.session == session)
        {
            sessions_.erase(it);
            return true;
        }
    }
    return false;
}

const ClientSession* SessionTable::Find(uint64_t player_id) const
{
    const auto it = sessions_.find(player_id);
    return it == sessions_.end() ? nullptr : &it->second;
}

bool SessionTable::Touch(uint64_t player_id, int64_t now_ms)
{
    auto it = sessions_.find(player_id);
    if (it == sessions_.end())
        return false;
    it->second.last_active_ms = now_ms;
    it->second.miss_count     = 0;
    return true;
}

std::vector<uint64_t> SessionTable::TickMiss(int64_t now_ms, const HeartbeatPolicy& policy)
{
    std::vector<uint64_t> kicked;
    for (auto& [id, s] : sessions_)
    {
        (void)id;
        // 超过一个心跳间隔还没动静，记一次漏报；达到阈值即判定掉线。
        if (now_ms - s.last_active_ms > policy.IntervalMs())
            ++s.miss_count;
        if (s.miss_count >= policy.miss)
            kicked.push_back(s.player_id);
    }
    for (uint64_t id : kicked)
        sessions_.erase(id);
    return kicked;
}

std::vector<uint64_t> SessionTable::Expire(int64_t now_ms, const HeartbeatPolicy& policy)
{
    std::vector<uint64_t> expired;
    for (auto it = sessions_.begin(); it != sessions_.end();)
    {
        if (now_ms - it->second.last_active_ms > policy.IdleTimeoutMs())
        {
            expired.push_back(it->first);
            it = sessions_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    return expired;
}

bool PendingReplyTable::Add(uint64_t sequence, const gb::SessionPtr& client,
                            uint64_t client_sequence, int64_t now_ms)
{
    if (!client)
        return false;
    PendingReply p;
    p.client          = client;
    p.client_sequence = client_sequence;
    p.created_ms      = now_ms;
    pending_[sequence] = std::move(p);
    return true;
}

bool PendingReplyTable::Take(uint64_t sequence, PendingReply& out)
{
    const auto it = pending_.find(sequence);
    if (it == pending_.end())
        return false;
    out = it->second;
    pending_.erase(it);
    return true;
}

std::size_t PendingReplyTable::Expire(int64_t now_ms, int64_t ttl_ms)
{
    const std::size_t before = pending_.size();
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        if (now_ms - it->second.created_ms > ttl_ms)
            it = pending_.erase(it);
        else
            ++it;
    }
    return before - pending_.size();
}

} // namespace gb::gateway
