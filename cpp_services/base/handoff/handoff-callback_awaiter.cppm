// ============================================================================
// gb.base.handoff : callback_awaiter — 回调式异步接口 → 可 co_await 的 Awaiter
// ============================================================================
module;
#include <coroutine>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

export module gb.base.handoff : callback_awaiter;
import :core;
export {
namespace gb
{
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
} // export
