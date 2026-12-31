module;
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <queue>
#include <unordered_map>
#include <vector>
#include <iostream>

#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.timer;

namespace gb
{
Timer::Timer(int64_t id, bool is_loop, std::chrono::milliseconds duration, TimerCallBack func, uint64_t owner)
    : active_(true)
    , id_(id)
    , loop_(is_loop)
    , duration_(duration)
    , call_func_(std::move(func))
    , owner_(owner)
{
}

int64_t Timer::Id() const
{
    return id_;
}

bool Timer::IsLoop() const
{
    return loop_;
}

void Timer::Cancel()
{
    active_ = false;
}

uint64_t Timer::Owner() const
{
    return owner_;
}


int64_t Timer::DurationTime() const
{
    return duration_.count();
}

 SteadyTimer::SteadyTimer(std::chrono::milliseconds time, int64_t id, bool loop, std::function<void()>&& callFunc, uint64_t owner)
     : Timer(id, loop, time, std::move(callFunc), owner)
     , end_time_point_(std::chrono::steady_clock::now() + time)
{
 }

bool SteadyTimer::IsExpired() const
{
    return std::chrono::steady_clock::now() > end_time_point_;

}

int64_t SteadyTimer::RemainingTime() const
{
	auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(end_time_point_ - std::chrono::steady_clock::now()).count();
	return remaining > 0 ? remaining : 0;
}

int64_t SteadyTimer::ExpireTicks() const
{
    return end_time_point_.time_since_epoch().count();
}

void SteadyTimer::Reset()
{
     // 循环定时器周期为 0 时至少推迟 1ms，避免同一帧内无限重复入堆。
     const auto period = duration_ > std::chrono::milliseconds::zero() ? duration_ : std::chrono::milliseconds(1);
     end_time_point_ = std::chrono::steady_clock::now() + period;
}

 SystemTimer::SystemTimer(std::chrono::milliseconds time, int64_t id, bool loop, std::function<void()>&& callFunc, uint64_t owner) 
     : Timer(id, loop, time, std::move(callFunc), owner)
     , end_time_point_(std::chrono::system_clock::now() + time)
{
    
 }

bool SystemTimer::IsExpired() const
{
    return std::chrono::system_clock::now() >= end_time_point_;
}

int64_t SystemTimer::RemainingTime() const
{
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(end_time_point_ - std::chrono::system_clock::now()).count();
     return remaining > 0 ? remaining : 0;
}

int64_t SystemTimer::ExpireTicks() const
{
    return end_time_point_.time_since_epoch().count();
}

void SystemTimer::Reset()
{
    const auto period = duration_ > std::chrono::milliseconds::zero() ? duration_ : std::chrono::milliseconds(1);
    end_time_point_ = std::chrono::system_clock::now() + period;
}

} // namespace gb
