module;
#include <chrono>

#include <string>
#include <vector>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <map>
#include <memory>
#include <unordered_map>
module gb.server.gateway.core;
import gb.contracts;
import gb.net.io;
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
    ClientSession out;
    return TakeBySession(session, out);
}

bool SessionTable::Take(uint64_t player_id, ClientSession& out)
{
    const auto it = sessions_.find(player_id);
    if (it == sessions_.end())
        return false;
    out = std::move(it->second);
    sessions_.erase(it);
    return true;
}

bool SessionTable::TakeBySession(const gb::SessionPtr& session, ClientSession& out)
{
    for (auto it = sessions_.begin(); it != sessions_.end(); ++it)
    {
        if (it->second.session == session)
        {
            out = std::move(it->second);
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

const ClientSession* SessionTable::FindBySession(const gb::SessionPtr& session) const
{
    if (!session)
        return nullptr;
    for (const auto& [id, s] : sessions_)
    {
        (void)id;
        if (s.session == session)
            return &s;
    }
    return nullptr;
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

std::vector<ClientSession> SessionTable::CollectStaleVerifications(int64_t now_ms,
                                                                  int64_t interval_ms) const
{
    std::vector<ClientSession> stale;
    if (interval_ms <= 0)
        return stale;
    for (const auto& [id, s] : sessions_)
    {
        (void)id;
        if (!s.session || s.token.empty())
            continue;
        if (now_ms - s.last_verified_ms < interval_ms)
            continue;
        stale.push_back(s);
    }
    return stale;
}

bool SessionTable::MarkVerified(uint64_t player_id, const gb::Session* session, int64_t now_ms)
{
    auto it = sessions_.find(player_id);
    if (it == sessions_.end() || !session || it->second.session.get() != session)
        return false;
    it->second.last_verified_ms = now_ms;
    return true;
}

std::vector<ClientSession> SessionTable::TakeMissed(int64_t now_ms,
                                                    const HeartbeatPolicy& policy)
{
    std::vector<ClientSession> kicked;
    const int64_t              interval_ms = policy.IntervalMs();
    if (interval_ms <= 0 || policy.miss <= 0)
        return kicked;
    const int64_t timeout_ms = interval_ms * policy.miss;
    for (auto& [id, s] : sessions_)
    {
        (void)id;
        const int64_t elapsed = now_ms - s.last_active_ms;
        if (elapsed <= 0)
        {
            s.miss_count = 0;
            continue;
        }
        // 按经过的完整心跳间隔数计算漏报次数，与 tick 频率无关：
        // interval=10s、miss=3 表示距上次活跃 >= 30s 才判掉线。
        const int missed = static_cast<int>(elapsed / interval_ms);
        s.miss_count     = missed > policy.miss ? policy.miss : missed;
        if (elapsed >= timeout_ms)
            kicked.push_back(s);
    }
    for (const auto& s : kicked)
        sessions_.erase(s.player_id);
    return kicked;
}

std::vector<ClientSession> SessionTable::TakeExpired(int64_t now_ms,
                                                     const HeartbeatPolicy& policy)
{
    std::vector<ClientSession> expired;
    for (auto it = sessions_.begin(); it != sessions_.end();)
    {
        if (now_ms - it->second.last_active_ms > policy.IdleTimeoutMs())
        {
            expired.push_back(it->second);
            it = sessions_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    return expired;
}

std::vector<uint64_t> SessionTable::TickMiss(int64_t now_ms, const HeartbeatPolicy& policy)
{
    auto                  kicked = TakeMissed(now_ms, policy);
    std::vector<uint64_t> ids;
    ids.reserve(kicked.size());
    for (const auto& s : kicked)
        ids.push_back(s.player_id);
    return ids;
}

std::vector<uint64_t> SessionTable::Expire(int64_t now_ms, const HeartbeatPolicy& policy)
{
    auto                  expired = TakeExpired(now_ms, policy);
    std::vector<uint64_t> ids;
    ids.reserve(expired.size());
    for (const auto& s : expired)
        ids.push_back(s.player_id);
    return ids;
}

void SessionDirectory::Bind(uint64_t player_id, const gb::Session* session, size_t worker_index)
{
    if (player_id == 0 || !session)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    // 同一会话改绑到新玩家：先清掉旧玩家映射，避免旧玩家解绑时误删新绑定。
    const auto old_sit = by_session_.find(session);
    if (old_sit != by_session_.end() && old_sit->second.player_id != player_id)
    {
        const auto old_pit = by_player_.find(old_sit->second.player_id);
        if (old_pit != by_player_.end() && old_pit->second == session)
            by_player_.erase(old_pit);
    }
    const auto pit = by_player_.find(player_id);
    if (pit != by_player_.end() && pit->second != session)
        by_session_.erase(pit->second);
    by_player_[player_id] = session;
    by_session_[session]  = Entry{player_id, worker_index};
}

void SessionDirectory::Unbind(uint64_t player_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto pit = by_player_.find(player_id);
    if (pit == by_player_.end())
        return;
    const auto sit = by_session_.find(pit->second);
    if (sit != by_session_.end() && sit->second.player_id == player_id)
        by_session_.erase(sit);
    by_player_.erase(pit);
}

void SessionDirectory::UnbindBySession(const gb::Session* session)
{
    if (!session)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto sit = by_session_.find(session);
    if (sit == by_session_.end())
        return;
    const uint64_t player_id = sit->second.player_id;
    by_session_.erase(sit);
    const auto pit = by_player_.find(player_id);
    if (pit != by_player_.end() && pit->second == session)
        by_player_.erase(pit);
}

bool SessionDirectory::TakeBySession(const gb::Session* session, uint64_t& player_id,
                                     size_t& worker_index)
{
    if (!session)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto sit = by_session_.find(session);
    if (sit == by_session_.end())
        return false;
    player_id    = sit->second.player_id;
    worker_index = sit->second.worker_index;
    by_session_.erase(sit);
    const auto pit = by_player_.find(player_id);
    if (pit != by_player_.end() && pit->second == session)
        by_player_.erase(pit);
    return true;
}

size_t SessionDirectory::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return by_session_.size();
}

bool PendingReplyTable::Add(uint64_t player_id, uint64_t sequence,
                            const gb::SessionPtr& client,
                            uint64_t client_sequence, int game_instance, int64_t now_ms)
{
    if (!client || player_id == 0 || game_instance <= 0)
        return false;
    // 同一 (player, sequence) 的等待项只允许属于当前客户端连接：顶号前旧连接未回包时，
    // 新连接复用同一 sequence 不得覆盖旧等待项（旧项会在重绑时被 PurgeBySession 清掉）。
    const auto existing = pending_.find(Key{player_id, sequence});
    if (existing != pending_.end() && existing->second.client.get() != client.get())
        return false;
    PendingReply p;
    p.player_id       = player_id;
    p.client          = client;
    p.client_sequence = client_sequence;
    p.game_instance   = game_instance;
    p.created_ms      = now_ms;
    pending_[Key{player_id, sequence}] = std::move(p);
    return true;
}

bool PendingReplyTable::Take(uint64_t player_id, uint64_t sequence, PendingReply& out)
{
    const auto it = pending_.find(Key{player_id, sequence});
    if (it == pending_.end())
        return false;
    out = it->second;
    pending_.erase(it);
    return true;
}

std::size_t PendingReplyTable::PurgeBySession(const gb::SessionPtr& client)
{
    if (!client)
        return 0;
    const std::size_t before = pending_.size();
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        if (it->second.client.get() == client.get())
            it = pending_.erase(it);
        else
            ++it;
    }
    return before - pending_.size();
}

std::size_t PendingReplyTable::Expire(int64_t now_ms, int64_t ttl_ms)
{
    const std::size_t before = pending_.size();
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        if (now_ms - it->second.created_ms >= ttl_ms)
            it = pending_.erase(it);
        else
            ++it;
    }
    return before - pending_.size();
}

} // namespace gb::gateway
