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
    using TimerCallBack = std::function<void()>;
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
    /// 到期时刻（各自时钟的 tick 表示）。只用于同一时钟队列内排序，避免比较器每次读时钟。
    virtual int64_t ExpireTicks() const = 0;
    int64_t         DurationTime() const;

protected:
    virtual void Reset() = 0;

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
    virtual int64_t ExpireTicks() const override;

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
    virtual int64_t ExpireTicks() const override;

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
    ~TimerManager();
    TimerManager(const TimerManager&) = delete;
    TimerManager& operator=(const TimerManager&) = delete;

    bool Update();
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
    int64_t RegisterTimerImpl(std::chrono::milliseconds time, std::function<void()>&& callFunc, bool loop, uint64_t owner, bool system);

    /// 堆条目只保存（到期时刻, id），不保存 Timer*：
    /// 取消/按 owner 清理时可以立即销毁 Timer（含回调捕获的 Lua state 引用），
    /// 堆中残留的过期条目在到达堆顶时按 id 查表丢弃，不存在悬空指针。
    struct TimerEntry
    {
        int64_t deadline = 0;
        int64_t id       = 0;
    };
    struct TimerCompare
    {
        bool operator()(const TimerEntry& l, const TimerEntry& r) const
        {
            if (l.deadline != r.deadline)
                return l.deadline > r.deadline; // 小顶堆：最早到期的在堆顶
            return l.id > r.id;                 // 同一时刻按注册顺序稳定触发
        }
    };
    using TimerQueue = std::priority_queue<TimerEntry, std::pmr::vector<TimerEntry>, TimerCompare>;
    void ProcessQueue(TimerQueue& timers);

private :
    TimerQueue steady_timers_{};
    TimerQueue system_timers_{};

    std::pmr::unordered_map<int64_t, std::unique_ptr<Timer>> all_timers_{};
    /// 正在执行回调（ProcessQueue 内）；期间 UnRegister 只置失效标记，不销毁正在/可能正在执行的 Timer。
    bool processing_ = false;
    /// 回调期间收到按 owner 清理请求：本帧结束后统一移除已失效 Timer。
    bool purge_inactive_pending_ = false;
	int64_t generate_timer_id_ = 0;
    std::atomic<bool> shutting_down_{false};
};

}
} // export
