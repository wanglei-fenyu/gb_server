// ============================================================================
// gb.runtime.http : await — HttpAwaitState 与 HttpCallAwaiter 协程挂起/恢复
// ============================================================================
module;
#include <source_location>
#include <lua.hpp>
#include <coroutine>
#include <functional>
#include <memory>
#include <utility>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <asio/ssl.hpp>

export module gb.runtime.http : await;
import gb.base.handoff;
import gb.base.log;
import gb.base.trace;
import gb.contracts;
import gb.net.base;
import gb.net.http;
import gb.runtime.network;
import gb.runtime.worker;
import gb.script.core;
export {
namespace gb {namespace http
{

namespace detail
{

template <typename T>
class HttpAwaitState
{
public:
    void Bind(std::coroutine_handle<> handle, WorkerExecutor exec)
    {
        handle_   = handle;
        executor_ = std::move(exec);
    }

    void Complete(std::shared_ptr<T> response, const std::error_code &ec)
    {
        response_ = std::move(response);
        ec_       = ec;
        if (!handoff_.TryComplete())
            return; // 尚未挂起（await_suspend 会看到已完成），或已完成过
        auto h = handle_;
        if (!executor_.schedule([h]() { h.resume(); }))
        {
            gb::log::Error(std::source_location::current(),
                "HttpCallAwaiter: 回投发起 Worker 失败（Worker 已关停或队列过载），改为回调线程内联恢复协程");
            h.resume();
        }
    }

    /// 返回 true 表示已挂起（等待 Complete），false 表示已经完成、不挂起。
    bool TrySuspend() noexcept { return handoff_.TrySuspend(); }

    std::shared_ptr<T> TakeResponse()
    {
        return std::move(response_);
    }

    std::error_code TakeError()
    {
        return ec_;
    }

private:
    std::shared_ptr<T>      response_{};
    std::error_code         ec_{};
    std::coroutine_handle<> handle_{};
    WorkerExecutor          executor_;
    gb::Handoff             handoff_;
};

template <typename T>
struct HttpCallAwaiter
{
public:
    using state_type = detail::HttpAwaitState<T>;
    using binder_type = std::function<void(const std::shared_ptr<state_type> &)>;

public:
    explicit HttpCallAwaiter(binder_type binder) :
        state_(std::make_shared<state_type>()), binder_(std::move(binder))
    {
    }

public:
    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        state_->Bind(handle, WorkerExecutor::Current(true));
        binder_(state_);
        return state_->TrySuspend();
    }

    std::shared_ptr<T> await_resume() { return state_->TakeResponse(); }

    std::error_code await_error() { return state_->TakeError(); }

private:
    std::shared_ptr<state_type> state_;
    binder_type                 binder_;
};

} // namespace detail

} // namespace http

}
} // export
