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

void TimerManager::Update()
{    
     while (!steady_timers_.empty()) 
     {
        auto timer = steady_timers_.top();
        if (!timer->active_) {
            steady_timers_.pop();
            all_timers_.erase(timer->Id());  //删除
            continue;
        }

        if (timer->IsExpired()) {
            steady_timers_.pop();
            // 回调异常不能逃逸到 worker 帧循环（否则线程 terminate），记录后继续
            try {
                (*timer)();
            } catch (const std::exception& e) {
                gb::log::Error(std::source_location::current(), "steady timer {} callback exception: {}", timer->Id(), e.what());
            } catch (...) {
                gb::log::Error(std::source_location::current(), "steady timer {} callback unknown exception", timer->Id());
            }
            if (timer->IsLoop()) {
                timer->Reset();
                steady_timers_.push(timer); // 重新加入循环定时器
            } else {
                all_timers_.erase(timer->Id()); // 从全局管理中删除
            }
        } 
        else {
            break;
        }
     }

     while (!system_timers_.empty()) 
     {
        auto timer = system_timers_.top();
        if (!timer->active_) {
            system_timers_.pop();
            all_timers_.erase(timer->Id());
            continue;
        }

        if (timer->IsExpired()) {
            system_timers_.pop();
            try {
                (*timer)();
            } catch (const std::exception& e) {
                gb::log::Error(std::source_location::current(), "system timer {} callback exception: {}", timer->Id(), e.what());
            } catch (...) {
                gb::log::Error(std::source_location::current(), "system timer {} callback unknown exception", timer->Id());
            }
            if (timer->IsLoop()) {
                timer->Reset();
                system_timers_.push(timer); // 重新加入循环定时器
            } else {
                all_timers_.erase(timer->Id()); // 从全局管理中删除
            }
        } 
        else {
            break;
        }
     }
}

int64_t TimerManager::RegisterTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    return RegisterTimer(std::chrono::milliseconds(milliseconds), std::move(callFunc), loop, owner);
}

int64_t TimerManager::RegisterTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    // 关闭期间拒绝新的定时器注册
    if (shutting_down_.load())
    {
        return -1;
    }
    
	auto id = ++generate_timer_id_;
	auto timer = std::make_unique<SteadyTimer>(time, id, loop, std::move(callFunc), owner);
	steady_timers_.push(timer.get());
	all_timers_.emplace(id, std::move(timer));
	return id;
}

int64_t TimerManager::RegisterSystemTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
	return RegisterSystemTimer(std::chrono::milliseconds(milliseconds), std::move(callFunc), loop, owner);
}

int64_t TimerManager::RegisterSystemTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop /*= false*/, uint64_t owner /*= 0*/)
{
    // 关闭期间拒绝新的定时器注册
    if (shutting_down_.load())
    {
        return -1;
    }
    
	auto id = ++generate_timer_id_;
	auto timer = std::make_unique<SystemTimer>(time, id, loop, std::move(callFunc), owner);
	system_timers_.push(timer.get());
	all_timers_.emplace(id, std::move(timer));
	return id;
}

void TimerManager::UnRegisterTimer(int64_t timerId)
{
	 auto it = all_timers_.find(timerId);
        if (it != all_timers_.end()) {
            it->second->Cancel(); //先标记为失效
            //all_timers_.erase(it);
        }
}

size_t TimerManager::UnRegisterTimersByOwner(uint64_t owner)
{
    if (owner == 0)
        return 0;
    size_t count = 0;
    for (auto& [id, timer] : all_timers_)
    {
        if (timer && timer->Owner() == owner && timer->active_)
        {
            timer->Cancel();
            ++count;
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
    
    // 取消所有未过期的定时器以防止它们被调度
    for (auto& [id, timer] : all_timers_)
    {
        if (!timer->IsExpired() && timer->active_)
        {
            timer->Cancel();
        }
    }
}

}
