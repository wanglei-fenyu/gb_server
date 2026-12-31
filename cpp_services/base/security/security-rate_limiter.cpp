module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <mutex>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.security;

namespace gb::security
{

FixedWindowLimiter::FixedWindowLimiter(size_t max_keys)
    : max_keys_(max_keys == 0 ? 1 : max_keys)
{
}

bool FixedWindowLimiter::Allow(std::string_view key, int64_t now_ms, int limit, int64_t window_ms)
{
    if (key.empty() || limit <= 0 || window_ms <= 0)
        return false;

    std::lock_guard<std::mutex> lock(mutex_);

    auto it = entries_.find(std::string(key));
    if (it == entries_.end())
    {
        if (entries_.size() >= max_keys_)
        {
            // 满表时先清理当前已过期的窗口；仍满则拒绝新 key。
            // 绝不 entries_.clear()：否则灌满随机 key 就能把已有 key 的限流计数一并重置。
            PruneLocked(now_ms, window_ms);
            if (entries_.size() >= max_keys_)
                return false;
        }
        entries_.emplace(std::string(key), Entry{now_ms, 1});
        return true;
    }

    Entry& e = it->second;
    if (now_ms - e.window_start_ms >= window_ms)
    {
        // 窗口滚动，重新计数
        e.window_start_ms = now_ms;
        e.count           = 1;
        return true;
    }
    if (e.count >= limit)
        return false;
    ++e.count;
    return true;
}

void FixedWindowLimiter::Reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

void FixedWindowLimiter::Prune(int64_t now_ms, int64_t window_ms)
{
    std::lock_guard<std::mutex> lock(mutex_);
    PruneLocked(now_ms, window_ms);
}

void FixedWindowLimiter::PruneLocked(int64_t now_ms, int64_t window_ms)
{
    if (window_ms <= 0)
        return;
    for (auto it = entries_.begin(); it != entries_.end();)
    {
        if (now_ms - it->second.window_start_ms >= window_ms)
            it = entries_.erase(it);
        else
            ++it;
    }
}

size_t FixedWindowLimiter::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

} // namespace gb::security
