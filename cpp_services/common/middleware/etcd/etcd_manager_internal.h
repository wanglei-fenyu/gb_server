#include "gb_base_prelude.h"
import gb.base.log;
import gb.base.metrics;

// EtcdManager 内部实现共享定义（仅 etcd_manager*.cpp 使用，不对外暴露）。
#pragma once
#include "network/asio_def.h"
#include "middleware/etcd/etcd_manager.h"


#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>

#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>

#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace gb {namespace detail
{
// ────────────────────────────────────────────────────────────────────────
// EtcdPoolAwaiter —— 在 EtcdManager 自有线程池上执行阻塞调用，
// 完成后回投到发起调用的 Worker 线程（协程恢复）。
// 与 ThreadPoolAwaiter 语义一致，但绝不使用全局 ThreadPoolScheduler
// （游戏业务重型计算专用，中间件禁用）。
// ────────────────────────────────────────────────────────────────────────

/// Etcd 协程等待的共享状态。
/// 原子双重校验模式：提交任务后先记录 suspend 状态，线程池完成时
/// 若已 suspend 则回投恢复，若尚未 suspend 则标记完成，
/// 由 await_suspend 检查后决定是否挂起。
template <typename T>
class EtcdPoolAwaitState
{
public:
    using TaskFunc = std::function<T()>;

    explicit EtcdPoolAwaitState(TaskFunc task) :
        task_(std::move(task))
    {
    }

    void Bind(std::coroutine_handle<> handle, WorkerPtr worker)
    {
        handle_ = handle;
        worker_ = std::move(worker);
    }

    /// 在 EtcdManager 自有线程池上执行，执行完后回投到发起 Worker。
    void ExecuteOnPool()
    {
        if constexpr (std::is_void_v<T>)
        {
            task_();
        }
        else
        {
            try
            {
                result_.emplace(task_());
            }
            catch (...)
            {
                exception_ = std::current_exception();
            }
        }
        NotifyCompleted();
    }

    /// 在 await_suspend 中调用。返回 true 表示协程需要挂起，
    /// false 表示任务已经完成不需要挂起。
    bool FinishSuspend()
    {
        suspend_finished_.store(true, std::memory_order_release);
        return !completed_.load(std::memory_order_acquire);
    }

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
        if (completed_.exchange(true, std::memory_order_acq_rel))
            return; // 已处理过

        if (suspend_finished_.load(std::memory_order_acquire))
        {
            auto h = handle_;
            auto w = std::move(worker_);
            w->Post([h]() { h.resume(); });
        }
        // 否则: FinishSuspend() 中的 completed_ 检查会发现并返回 false
    }

private:
    TaskFunc                     task_;
    std::optional<T>             result_{};
    std::exception_ptr           exception_{};
    std::coroutine_handle<>      handle_{};
    WorkerPtr                    worker_;
    std::atomic<bool>            suspend_finished_{false};
    std::atomic<bool>            completed_{false};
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
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            gb::log::Warn(std::source_location::current(), "EtcdPoolAwaiter used outside of Worker thread, running inline");
            state_->Bind(handle, WorkerPtr{});
            state_->ExecuteOnPool();
            return false;
        }
        state_->Bind(handle, worker);
        Asio::post(pool_, [state = state_]() { state->ExecuteOnPool(); });
        return state_->FinishSuspend();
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
