module;

#include <chrono>
#include <memory>
#include <utility>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <functional>
#include <vector>
#include <atomic>
#include <string>
#include <unordered_map>
#include <array>
#include <mutex>
#include <unordered_set>
#include <coroutine>
#include <optional>
module gb.runtime.network;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
namespace gb
{

RpcTimerPoolPtr& GetCurrentThreadTimerPool()
{
    // 每个 IO 线程有独立的 timer pool
    thread_local RpcTimerPoolPtr pool = std::make_shared<RpcTimerPool>();
    return pool;
}

RpcTimerPool::TimerHandlePtr RpcTimerPool::Acquire(IoService& ios)
{
    TimerHandlePtr handle;

    if (!available_.empty())
    {
        handle = std::move(available_.back());
        available_.pop_back();
    }

    if (!handle)
    {
        // 池中没有可用的 timer，创建新的
        handle = std::make_shared<TimerHandle>(ios, next_id_++);
        pool_size_.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
        // 重置 timer 到新的 io_service（显式析构后原位重建）
        using TimerType = Asio::steady_timer;
        handle->timer.~TimerType();
        new (&handle->timer) Asio::steady_timer(ios);
        handle->ios = &ios;
        handle->id = next_id_++;
    }

    in_use_.fetch_add(1, std::memory_order_relaxed);
    return handle;
}

void RpcTimerPool::Release(TimerHandlePtr handle)
{
    if (!handle)
        return;

    // 取消 timer
    handle->timer.cancel();

    available_.push_back(std::move(handle));

    in_use_.fetch_sub(1, std::memory_order_relaxed);
}

void RpcTimerPool::PreWarm(IoService& ios, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        auto handle = std::make_shared<TimerHandle>(ios, next_id_++);
        available_.push_back(std::move(handle));
    }
    pool_size_.fetch_add(count, std::memory_order_relaxed);
}

} // namespace gb
