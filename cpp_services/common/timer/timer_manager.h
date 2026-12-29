#include "gb_base_prelude.h"
import gb.base.timer;

#pragma once
#include <queue>
#include <unordered_map>
#include <memory>
#include <vector>
#include <memory_resource>
#include <atomic>

namespace gb
{

class TimerManager
{
public:
    TimerManager() = default;
    
    void Update();
    int64_t RegisterTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop = false, uint64_t owner = 0);
    int64_t RegisterTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop = false, uint64_t owner = 0);
    int64_t RegisterSystemTimer(int64_t milliseconds, std::function<void()>&& callFunc, bool loop = false, uint64_t owner = 0);
    int64_t RegisterSystemTimer(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop = false, uint64_t owner = 0);
    void    UnRegisterTimer(int64_t timerId);
    /// 取消指定归属标签的全部定时器（Lua 热重载时清理旧脚本代定时器）
    size_t  UnRegisterTimersByOwner(uint64_t owner);
    Timer*  GetTimer(int64_t timerId);

public:
    /// 进入关闭模式：完成当前帧定时器，取消其他
    void EnterShutdownMode();
    
    /// 检查定时器管理器是否处于关闭模式
    bool IsShuttingDown() const { return shutting_down_.load(); }

private:
    struct SteadyCompare
    {
        bool operator()(const SteadyTimer* l, const SteadyTimer* r) const 
        {
            return l->end_time_point_ > r->end_time_point_ || (l->end_time_point_ == r->end_time_point_ && l->Id() > r->Id());
        }
    };

    struct SystemCompare {
		bool operator()(const SystemTimer* l, const SystemTimer* r) const
		{
			return l->end_time_point_ > r->end_time_point_ || (l->end_time_point_ == r->end_time_point_ && l->Id() > r->Id());
		}
    };

private :
    std::priority_queue<SteadyTimer*, std::pmr::vector<SteadyTimer*>, SteadyCompare> steady_timers_{}; // 大顶堆
    std::priority_queue<SystemTimer*, std::pmr::vector<SystemTimer*>, SystemCompare> system_timers_{};

    std::pmr::unordered_map<int64_t, std::unique_ptr<Timer>> all_timers_{};
	int64_t generate_timer_id_ = 0;
    std::atomic<bool> shutting_down_{false};
};

}
