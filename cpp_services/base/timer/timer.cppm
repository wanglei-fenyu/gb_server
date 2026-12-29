// ============================================================================
// gb.base.timer — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：timer/timer.h, timer/timer_manager.h
// ============================================================================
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

export module gb.base.timer;
export {
namespace gb
{

class Timer
{
    using TimerCallBack = std::function<void()> ;
    friend class TimerManager;

public:
    Timer(int64_t id, bool is_loop, std::chrono::milliseconds duration, TimerCallBack func, uint64_t owner = 0);
    virtual ~Timer() = default;

    int64_t Id() const;
    bool    IsLoop() const;
    void    Cancel();
    /// 归属标签：0 = C++ 侧定时器；非 0 = 某代 Lua 脚本创建（热重载时按代取消）
    uint64_t Owner() const;
    virtual bool IsExpired() const = 0;
    virtual int64_t RemainingTime() const = 0;
    int64_t         DurationTime() const;

protected:
    virtual void Reset() = 0;
    void operator()() const;

protected:
    bool	active_;
    int64_t id_;
    bool    loop_;
    std::chrono::milliseconds duration_;
    TimerCallBack     call_func_;
    uint64_t          owner_ = 0;
};

class SteadyTimer :public Timer
{
    friend class TimerManager;
public:
    SteadyTimer(std::chrono::milliseconds time, int64_t id, bool loop, std::function<void()>&& callFunc, uint64_t owner = 0);
    virtual bool IsExpired() const override;
    virtual int64_t RemainingTime() const override;

protected:
    virtual void Reset() override;

private:
    std::chrono::steady_clock::time_point end_time_point_;
};


class SystemTimer : public Timer
{
    friend class TimerManager;
public:
    SystemTimer(std::chrono::milliseconds time, int64_t id, bool loop, std::function<void()>&& callFunc, uint64_t owner = 0);
    virtual bool IsExpired() const override;
    virtual int64_t RemainingTime() const override;

protected:
    virtual void Reset() override;

private:
    std::chrono::system_clock::time_point end_time_point_;
};













}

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
} // export
