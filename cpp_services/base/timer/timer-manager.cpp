module;
#include <exception>
#include <source_location>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <queue>
#include <unordered_map>
#include <vector>

#include <utility>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>
#include <asio/steady_timer.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.timer;
import gb.base.log;

namespace gb
{

// 定时器调度不变量：
//   1. 堆里只存 (deadline, id)，Timer 对象由 all_timers_ 独占持有；
//      取消/按 owner 清理会立即销毁 Timer（回调捕获的状态随之释放），
//      堆里的陈旧条目在到达堆顶时按 id 查表丢弃，绝不解引用失效指针。
//   2. 回调执行期间（processing_）只标记 active_=false 并延后销毁，
//      因此回调自身或其它回调取消它时，当前帧不会销毁正在使用的 Timer。
//   3. 循环定时器回调返回后重新检查 active_：回调内 UnRegister 后不再入堆。
//      已取消的定时器不会重新入堆，也不在表中留下不可取消的残留。

TimerManager::~TimerManager()
{
    // 不执行用户回调；先取消，再释放表与堆（堆只存值，不持有 Timer）。
    for (auto& [id, timer] : all_timers_)
    {
        if (timer)
            timer->Cancel();
    }
    steady_timers_ = {};
    system_timers_ = {};
    all_timers_.clear();
}

bool TimerManager::Update()
{
    // 回调中允许 Register/UnRegister，但不允许重入同一帧队列。
    if (processing_)
        return false;
    processing_ = true;
    ProcessQueue(steady_timers_);
    ProcessQueue(system_timers_);
    processing_ = false;

    // 执行回调期间被取消的定时器现在可以安全销毁（包括回调捕获的脚本状态）。
    if (purge_inactive_pending_ || shutting_down_.load())
    {
        purge_inactive_pending_ = false;
        for (auto it = all_timers_.begin(); it != all_timers_.end();)
        {
            if (!it->second || !it->second->active_)
                it = all_timers_.erase(it);
            else
                ++it;
        }
    }
    return true;
}

void TimerManager::ProcessQueue(TimerQueue& timers)
{
    while (!timers.empty())
    {
        const TimerEntry entry = timers.top();
        auto it = all_timers_.find(entry.id);
        if (it == all_timers_.end())
        {
            timers.pop(); // 已取消并移除的陈旧条目
            continue;
        }
        Timer* timer = it->second.get();
        if (!timer || !timer->active_)
        {
            timers.pop();
            all_timers_.erase(it);
            continue;
        }
        if (!timer->IsExpired())
            break;
        timers.pop();

        // 执行回调：异常一律记录并继续处理后续定时器，绝不逃逸到帧循环。
        try
        {
            if (timer->call_func_)
                timer->call_func_();
        }
        catch (const std::exception& e)
        {
            try
            {
                gb::log::Error(std::source_location::current(), "timer {} callback exception: {}", entry.id, e.what());
            }
            catch (...) {}
        }
        catch (...)
        {
            try
            {
                gb::log::Error(std::source_location::current(), "timer {} callback unknown exception", entry.id);
            }
            catch (...) {}
        }

        // 回调可能 UnRegister 自己或其它定时器、也可能清空表；重新按 id 查找，
        // 绝不复用回调前取得的指针做续期/删除决策。
        auto cur = all_timers_.find(entry.id);
        if (cur == all_timers_.end() || !cur->second)
            continue;
        Timer* current = cur->second.get();
        if (current->active_ && current->loop_)
        {
            current->Reset();
            timers.push(TimerEntry{current->ExpireTicks(), entry.id});
        }
        else
        {
            // 一次性定时器，或回调中已取消（含自取消的循环定时器）：销毁并从表中移除。
            all_timers_.erase(cur);
        }
    }
}

int64_t TimerManager::RegisterTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    return RegisterTimer(std::chrono::milliseconds(milliseconds), std::move(callFunc), loop, owner);
}

int64_t TimerManager::RegisterTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    return RegisterTimerImpl(time, std::move(callFunc), loop, owner, false);
}

int64_t TimerManager::RegisterSystemTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    return RegisterSystemTimer(std::chrono::milliseconds(milliseconds), std::move(callFunc), loop, owner);
}

int64_t TimerManager::RegisterSystemTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    return RegisterTimerImpl(time, std::move(callFunc), loop, owner, true);
}

int64_t TimerManager::RegisterTimerImpl(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop, uint64_t owner, bool system)
{
    if (shutting_down_.load())
        return -1;
    if (generate_timer_id_ == INT64_MAX)
        return -1;
    const int64_t id = generate_timer_id_ + 1;

    std::unique_ptr<Timer> created;
    try
    {
        if (system)
            created = std::make_unique<SystemTimer>(time, id, loop, std::move(callFunc), owner);
        else
            created = std::make_unique<SteadyTimer>(time, id, loop, std::move(callFunc), owner);
    }
    catch (...)
    {
        return -1;
    }
    const int64_t deadline = created->ExpireTicks();

    auto [it, inserted] = all_timers_.emplace(id, std::move(created));
    if (!inserted)
        return -1;
    try
    {
        (system ? system_timers_ : steady_timers_).push(TimerEntry{deadline, id});
    }
    catch (...)
    {
        all_timers_.erase(it);
        return -1;
    }
    generate_timer_id_ = id;
    return id;
}

void TimerManager::UnRegisterTimer(int64_t timerId)
{
    auto it = all_timers_.find(timerId);
    if (it == all_timers_.end() || !it->second)
        return;
    it->second->Cancel();
    if (processing_)
    {
        // 回调执行期间不能销毁，可能仍在栈上使用；本帧结束后统一清理。
        purge_inactive_pending_ = true;
        return;
    }
    all_timers_.erase(it);
}

size_t TimerManager::UnRegisterTimersByOwner(uint64_t owner)
{
    if (owner == 0)
        return 0; // C++ 侧定时器永不被按代清理
    size_t count = 0;
    for (auto it = all_timers_.begin(); it != all_timers_.end();)
    {
        Timer* timer = it->second.get();
        if (!timer || timer->Owner() != owner)
        {
            ++it;
            continue;
        }
        if (timer->active_)
            ++count;
        timer->Cancel();
        if (processing_)
        {
            purge_inactive_pending_ = true;
            ++it;
        }
        else
        {
            it = all_timers_.erase(it);
        }
    }
    return count;
}

Timer* TimerManager::GetTimer(int64_t timerId)
{
    auto it = all_timers_.find(timerId);
    return (it != all_timers_.end()) ? it->second.get() : nullptr;
}

void TimerManager::EnterShutdownMode()
{
    shutting_down_.store(true);
    gb::log::Info(std::source_location::current(), "TimerManager entering shutdown mode - completing current frame timers, cancelling future ones");

    // 只取消“尚未到期”的定时器：本帧已到期的定时器继续完成（4 阶段关闭语义），
    // 未到期的立即取消；不在回调执行期间时可直接销毁以释放回调持有资源。
    for (auto it = all_timers_.begin(); it != all_timers_.end();)
    {
        Timer* timer = it->second.get();
        if (!timer)
        {
            ++it;
            continue;
        }
        if (timer->active_ && !timer->IsExpired())
        {
            timer->Cancel();
            if (!processing_)
            {
                it = all_timers_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

} // namespace gb
