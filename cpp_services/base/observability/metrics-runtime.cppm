// ============================================================================
// gb.base.metrics : runtime — ThreadPool 与 Worker 运行指标
// ============================================================================
module;
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

export module gb.base.metrics : runtime;
import :core;
import :group;
export {
// 抢占式线程池监控指标：配置是否启用、线程数、队列积压、任务投递/执行/丢弃与耗时。
// 由 ThreadPool 内部埋点（默认指向进程全局 Registry），Metrics 门面统一登记 HELP。


namespace gb::metrics
{

class ThreadPoolMetrics : public MetricGroup
{
public:
    ThreadPoolMetrics() : ThreadPoolMetrics(Registry::Instance()) {}
    explicit ThreadPoolMetrics(Registry& reg) : MetricGroup(reg)
    {
        Help("gb_thread_pool_enabled", "Preemptive thread pool enabled (1=started, 0=disabled/stopped).");
        Help("gb_thread_pool_threads", "Number of running preemptive thread pool threads.");
        Help("gb_thread_pool_pending_tasks", "Number of queued preemptive thread pool tasks.");
        Help("gb_thread_pool_tasks_submitted_total", "Total tasks submitted to the preemptive thread pool.");
        Help("gb_thread_pool_tasks_executed_total", "Total tasks executed by the preemptive thread pool.");
        Help("gb_thread_pool_tasks_discarded_total",
             "Total tasks discarded because the preemptive thread pool was not running.");
        Help("gb_thread_pool_task_duration_seconds", "Preemptive thread pool task execution duration in seconds.");
    }

    /// 启动时（含未启用）记录配置态；队列初始为 0 也登记，
    /// 这样 Grafana 的「队列积压」面板在未启用时显示 0 而不是 No data。
    void OnStarted(size_t threads) const
    {
        reg_.SetGauge("gb_thread_pool_enabled", threads > 0 ? 1.0 : 0.0);
        reg_.SetGauge("gb_thread_pool_threads", static_cast<double>(threads));
        SetPending(0);
    }

    void OnStopped() const
    {
        reg_.SetGauge("gb_thread_pool_enabled", 0.0);
        reg_.SetGauge("gb_thread_pool_threads", 0.0);
        SetPending(0);
    }

    void SetPending(size_t count) const
    {
        reg_.SetGauge("gb_thread_pool_pending_tasks", static_cast<double>(count));
    }

    void OnSubmitted(size_t pending) const
    {
        reg_.Inc("gb_thread_pool_tasks_submitted_total");
        SetPending(pending);
    }

    void OnExecuted(double seconds, size_t pending) const
    {
        reg_.Inc("gb_thread_pool_tasks_executed_total");
        reg_.Observe("gb_thread_pool_task_duration_seconds", seconds);
        SetPending(pending);
    }

    void OnDiscarded() const { reg_.Inc("gb_thread_pool_tasks_discarded_total"); }
};

} // namespace gb::metrics

// 单个 Worker 的运行指标（每 Worker 一个实例，只由所属 Worker 线程调用）：
//   - 每帧写入队列深度/过载/挂起 RPC；
//   - 线程 CPU 占用率、任务速率、帧耗时按 1s 窗口汇总后写入，避免每帧反复抢全局锁。


namespace gb::metrics
{

class WorkerMetrics : public MetricGroup
{
public:
    explicit WorkerMetrics(std::string worker_label,
                           Registry& reg = Registry::Instance());

    /// 每帧采样一次；frame_ms 为本帧 ProcessFrame 的耗时（毫秒）。
    void SampleFrame(size_t queue_depth, bool overloaded, size_t pending_rpcs, double frame_ms);

    /// 每从事件队列取出并执行一个任务调用一次。
    void OnTaskExecuted() { ++tasks_in_window_; }

private:
    static uint64_t CurrentThreadCpuTimeNs();

    std::string worker_label_;
    std::chrono::steady_clock::time_point window_start_{std::chrono::steady_clock::time_point::min()};
    uint64_t    last_cpu_ns_{0};
    uint64_t    tasks_in_window_{0};
    uint64_t    frames_in_window_{0};
    double      frame_ms_sum_{0.0};
    double      frame_ms_max_{0.0};
};

} // namespace gb::metrics
} // export
