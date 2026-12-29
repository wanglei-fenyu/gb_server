// ============================================================================
// gb.middleware.etcd : detail — EtcdPoolAwaiter 自有线程池协程等待器
// ============================================================================
module;
#include <source_location>
#include <asio.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <functional>
#include <memory>
#include <type_traits>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <utility>

export module gb.middleware.etcd : detail;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
import :manager;
export {
// EtcdManager 内部实现共享定义（仅 etcd_manager*.cpp 使用，不对外暴露）。





namespace gb {namespace detail
{
// ────────────────────────────────────────────────────────────────────────
// EtcdPoolAwaiter —— 在 EtcdManager 自有线程池上执行阻塞调用，
// 完成后回投到发起调用的 Worker 线程（协程恢复）。
// 与 ThreadPoolAwaiter 语义一致，但绝不使用全局 ThreadPoolScheduler
// （游戏业务重型计算专用，中间件禁用）。
// ────────────────────────────────────────────────────────────────────────

/// Etcd 协程等待的共享状态。
/// 挂起/完成由单个 gb::Handoff 原子状态机裁决（杜绝双重恢复与丢失唤醒）。
template <typename T>
class EtcdPoolAwaitState
{
public:
    using TaskFunc = std::function<T()>;

    explicit EtcdPoolAwaitState(TaskFunc task) :
        task_(std::move(task))
    {
    }

    void Bind(std::coroutine_handle<> handle, EtcdPoster poster)
    {
        handle_ = handle;
        poster_ = std::move(poster);
    }

    /// 在 EtcdManager 自有线程池上执行，执行完后回投到发起 Worker。
    /// 任务异常（含 void 任务）捕获后保存，由 TakeResult 在 await_resume 处重抛。
    void ExecuteOnPool()
    {
        try
        {
            if constexpr (std::is_void_v<T>)
                task_();
            else
                result_.emplace(task_());
        }
        catch (...)
        {
            exception_ = std::current_exception();
        }
        NotifyCompleted();
    }

    /// 在 await_suspend 中调用。返回 true 表示协程需要挂起，
    /// false 表示任务已经完成不需要挂起。
    bool TrySuspend() noexcept { return handoff_.TrySuspend(); }

    T TakeResult()
    {
        if (exception_)
            std::rethrow_exception(exception_);
        if constexpr (!std::is_void_v<T>)
        {
            return std::move(*result_);
        }
    }

private:
    void NotifyCompleted()
    {
        if (!handoff_.TryComplete())
            return; // 尚未挂起（await_suspend 会看到已完成），或已完成过

        auto h = handle_;
        auto p = std::move(poster_);
        if (p && p([h]() { h.resume(); }))
            return;
        if (p)
        {
            gb::log::Error(std::source_location::current(),
                "EtcdPoolAwaiter: 回投发起 Worker 失败（Worker 已关停或队列过载），改为池线程内联恢复协程");
        }
        h.resume();
    }

private:
    TaskFunc                     task_;
    std::optional<T>             result_{};
    std::exception_ptr           exception_{};
    std::coroutine_handle<>      handle_{};
    EtcdPoster                   poster_;
    gb::Handoff                  handoff_;
};

/// Etcd 协程可等待对象。
/// 用法：co_await EtcdPoolAwaiter<T>(op_pool_, lambda)
template <typename T>
struct EtcdPoolAwaiter
{
    using state_type = EtcdPoolAwaitState<T>;

    explicit EtcdPoolAwaiter(Asio::thread_pool& pool, typename state_type::TaskFunc task) :
        pool_(pool),
        state_(std::make_shared<state_type>(std::move(task)))
    {
    }

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        const auto& hooks  = GetEtcdRuntimeHooks();
        EtcdPoster  poster = hooks.current_poster ? hooks.current_poster() : EtcdPoster{};
        if (!poster)
        {
            gb::log::Warn(std::source_location::current(), "EtcdPoolAwaiter used outside of Worker thread, running inline");
            state_->Bind(handle, EtcdPoster{});
            state_->ExecuteOnPool();
            return false;
        }
        state_->Bind(handle, std::move(poster));
        Asio::post(pool_, [state = state_]() { state->ExecuteOnPool(); });
        return state_->TrySuspend();
    }

    T await_resume() { return state_->TakeResult(); }

private:
    Asio::thread_pool&           pool_;
    std::shared_ptr<state_type>  state_;
};
} // namespace detail

using detail::EtcdPoolAwaiter;

// ── RunOpResult 模板（Async* 命令共用，需在调用方编译单元可见）──
/// 通用包装：在 EtcdManager 自有线程池上执行 op，成功则 convert(resp)，失败/异常映射错误码。
/// 返回 Lazy<EtcdResult<T>>，在发起 Worker 线程继续。
template<typename T>
async_simple::coro::Lazy<EtcdResult<T>> EtcdManager::RunOpResult(
    SyncClientPtr client,
    RawOpFn op,
    std::function<EtcdResult<T>(const etcd::Response&)> convert)
{
    try
    {
        auto resp = co_await RunOp(client, op);
        if (resp.is_ok())
            co_return convert(resp);
        co_return EtcdResult<T>{MapError(resp.error_code())};
    }
    catch (const std::exception& e)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] op exception: {}", e.what());
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
    catch (...)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] op non-std exception escaped");
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
}

}
} // export
