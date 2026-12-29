// ============================================================================
// gb.base.security : rate_limiter — 进程内固定窗口限流器
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

export module gb.base.security : rate_limiter;
export {
// 固定窗口限流器（进程内）。
//
// 用于登录/注册接口按 IP、用户名限流：
//   FixedWindowLimiter limiter;
//   if (!limiter.Allow("login:ip:" + ip, now_ms, 20, 60000)) { /* 429 */ }
//
// 注意：非线程安全，请在单一线程（如 HTTP 所在的 io_context 线程）调用。
// 条目数有上限：超过 max_keys 时先清理过期窗口，仍超限则整体清空（宁可短暂放宽也不无限增长）。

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
    size_t Size() const { return entries_.size(); }

private:
    struct Entry
    {
        int64_t window_start_ms{0};
        int     count{0};
    };

    size_t                                  max_keys_;
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace gb::security
} // export
