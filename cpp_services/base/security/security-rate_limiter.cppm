// ============================================================================
// gb.base.security : rate_limiter — 进程内固定窗口限流器
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <mutex>

export module gb.base.security : rate_limiter;
export {
// 固定窗口限流器（进程内）。
//
// 用于登录/注册接口按 IP、用户名限流：
//   FixedWindowLimiter limiter;
//   if (!limiter.Allow("login:ip:" + ip, now_ms, 20, 60000)) { /* 429 */ }
//
// 线程安全（内部互斥，允许 HTTP/NATS 等不同线程共享同一个限流器）。
// 条目数有上限：超过 max_keys 时先清理过期窗口，仍超限则**拒绝新 key**（不整体清空，
// 否则攻击者灌满随机 key 即可重置所有计数、绕过登录限流）。

namespace gb::security
{

class FixedWindowLimiter
{
public:
    explicit FixedWindowLimiter(size_t max_keys = 100000);

    /// 尝试放行一次。key 为空 / limit<=0 / window_ms<=0 时拒绝。
    /// now_ms 由调用方传入（单调时钟毫秒，便于测试注入）。
    bool Allow(std::string_view key, int64_t now_ms, int limit, int64_t window_ms);

    /// 清空全部计数。
    void Reset();

    /// 移除已过期窗口。
    void Prune(int64_t now_ms, int64_t window_ms);

    /// 当前跟踪的 key 数量。
    size_t Size() const;

private:
    void PruneLocked(int64_t now_ms, int64_t window_ms);

    struct Entry
    {
        int64_t window_start_ms{0};
        int     count{0};
    };

    size_t                                  max_keys_;
    mutable std::mutex                      mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace gb::security
} // export
