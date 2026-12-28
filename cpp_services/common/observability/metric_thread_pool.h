#pragma once
// 抢占式线程池监控指标：配置是否启用、线程数、队列积压、任务投递/执行/丢弃与耗时。
// 由 ThreadPool 内部埋点（默认指向进程全局 Registry），Metrics 门面统一登记 HELP。
#include "observability/metric_group.h"

#include <cstddef>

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
