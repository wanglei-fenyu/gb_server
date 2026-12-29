// ============================================================================
// gb.base.handoff : handoff — Handoff 单原子三态挂起/完成裁决
// ============================================================================
module;
#include <atomic>
#include <cstdint>

export module gb.base.handoff : core;
export {
namespace gb
{

/// 单原子三态挂起/完成裁决。
///
/// 状态迁移（CAS 裁决，输赢只有一方）：
///   Pending --TrySuspend--> Suspended
///   Pending --TryComplete--> Completed   （消费者之后的 TrySuspend 返回 false）
///   Suspended --TryComplete--> Resumed   （返回 true：由本次唯一负责 resume）
///
/// 保证：
///   - 消费者 TrySuspend 与生产者 TryComplete 任意交错，恰好一方决定「是否挂起 / 是否恢复」；
///   - 重复 TryComplete 返回 false，不会双重 resume；
///   - 结果数据在 TryComplete 之前写入、TrySuspend 之后读取，靠 acq_rel 建立 happens-before。
class Handoff
{
public:
    /// 消费者（await_suspend）：尝试进入挂起态。
    /// 返回 true = 已挂起，生产者完成后必须且只会恢复一次；
    /// 返回 false = 生产者已先完成，调用方不得挂起（await_suspend 返回 false）。
    bool TrySuspend() noexcept
    {
        std::uint8_t expected = kPending;
        return state_.compare_exchange_strong(expected, kSuspended,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    /// 生产者（完成回调）：返回 true 表示消费者已挂起，由本次唯一负责投递 resume。
    /// 消费者尚未挂起（返回 false）时由 consumer 的 TrySuspend 看到 kCompleted 并内联继续；
    /// 重复调用返回 false。
    bool TryComplete() noexcept
    {
        for (;;)
        {
            std::uint8_t cur = state_.load(std::memory_order_acquire);
            if (cur == kPending)
            {
                if (state_.compare_exchange_weak(cur, kCompleted,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    return false;
                }
            }
            else if (cur == kSuspended)
            {
                if (state_.compare_exchange_weak(cur, kResumed,
                        std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    return true;
                }
            }
            else
            {
                return false;
            }
        }
    }

    bool Completed() const noexcept
    {
        const auto s = state_.load(std::memory_order_acquire);
        return s == kCompleted || s == kResumed;
    }

private:
    static constexpr std::uint8_t kPending   = 0;
    static constexpr std::uint8_t kSuspended = 1;
    static constexpr std::uint8_t kCompleted = 2;
    static constexpr std::uint8_t kResumed   = 3;
    std::atomic<std::uint8_t> state_{kPending};
};

/// 把回调投递到目标线程（通常是发起协程的 Worker）；返回 false 表示投递失败
} // namespace gb
} // export
