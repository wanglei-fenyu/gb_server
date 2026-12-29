module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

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

    auto it = entries_.find(std::string(key));
    if (it == entries_.end())
    {
        if (entries_.size() >= max_keys_)
        {
            Prune(now_ms, window_ms);
            if (entries_.size() >= max_keys_)
                entries_.clear();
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
    entries_.clear();
}

void FixedWindowLimiter::Prune(int64_t now_ms, int64_t window_ms)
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

} // namespace gb::security
