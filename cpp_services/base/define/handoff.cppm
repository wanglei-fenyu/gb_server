// ============================================================================
// gb.base.handoff — 协程挂起/恢复握手原语（gb_base，无第一方依赖）
//
// 解决两类并发问题：
//   1. awaiter 的「挂起/完成」双重握手只能用单个原子状态机裁决，
//      不能拆成两个原子变量（否则会出现双重 resume 或丢失唤醒）；
//   2. 异步回调恢复协程时，必须回投到发起调用的 Worker 线程，
//      投递失败时明确降级并记录日志，而不是静默丢失恢复。
// ============================================================================
module;
#include <atomic>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

export module gb.base.handoff;

export namespace gb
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
/// （目标已关停 / 队列过载 / 无可用 Worker），由调用方决定降级策略。
using CoroResumePoster = std::function<bool(std::function<void()>)>;

/// 中间件协程恢复所需的运行时钩子（由装配层注入，中间件不依赖 gb_runtime）。
struct CoroRuntimeHooks
{
    /// 获取「当前线程所属 Worker」的回投器；不在 Worker 线程时返回空。
    std::function<CoroResumePoster()> current_poster;
};

void SetCoroRuntimeHooks(CoroRuntimeHooks hooks);
const CoroRuntimeHooks& GetCoroRuntimeHooks();

/// 当前线程所属 Worker 的回投器；未注入钩子或不在 Worker 线程时返回空。
CoroResumePoster CurrentCoroResumePoster();

/// 恢复协程句柄：
///   - poster 非空 → 投递到发起线程恢复；
///   - 投递失败 → 打 Error 日志后降级为当前线程内联恢复（避免协程永久挂起）；
///   - poster 为空（未配置回投 / 非 Worker 线程发起）→ 当前线程内联恢复。
void ResumeCoroutine(std::coroutine_handle<> handle, CoroResumePoster poster);

/// 回调式异步接口 → 可 co_await 的 Awaiter。
///
/// 用法：
///   T v = co_await gb::CallbackAwaiter<T>(
///       [&](std::function<void(T)> done) { StartAsync([done](T v) { done(v); }); });
///
/// 完成回调可能在 starter 内同步触发（此时不挂起）；恢复统一经 poster 回到发起线程。
template <typename T>
class CallbackAwaiter
{
public:
    using CompleteFn = std::function<void(T)>;
    using Starter    = std::function<void(CompleteFn)>;

    explicit CallbackAwaiter(Starter starter) :
        state_(std::make_shared<State>())
    {
        state_->starter = std::move(starter);
    }

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        State& s = *state_;
        s.handle = handle;
        s.poster = CurrentCoroResumePoster();
        s.starter([state = state_](T value) mutable {
            state->result.emplace(std::move(value));
            if (state->handoff.TryComplete())
                ResumeCoroutine(state->handle, std::move(state->poster));
        });
        return s.handoff.TrySuspend();
    }

    T await_resume() { return std::move(*state_->result); }

private:
    struct State
    {
        Starter                 starter;
        std::optional<T>        result;
        std::coroutine_handle<> handle{};
        CoroResumePoster        poster;
        Handoff                 handoff;
    };

    std::shared_ptr<State> state_;
};

/// void 特化：完成回调不带值。
template <>
class CallbackAwaiter<void>
{
public:
    using CompleteFn = std::function<void()>;
    using Starter    = std::function<void(CompleteFn)>;

    explicit CallbackAwaiter(Starter starter) :
        state_(std::make_shared<State>())
    {
        state_->starter = std::move(starter);
    }

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        State& s = *state_;
        s.handle = handle;
        s.poster = CurrentCoroResumePoster();
        s.starter([state = state_]() mutable {
            if (state->handoff.TryComplete())
                ResumeCoroutine(state->handle, std::move(state->poster));
        });
        return s.handoff.TrySuspend();
    }

    void await_resume() noexcept {}

private:
    struct State
    {
        Starter                 starter;
        std::coroutine_handle<> handle{};
        CoroResumePoster        poster;
        Handoff                 handoff;
    };

    std::shared_ptr<State> state_;
};

} // namespace gb
