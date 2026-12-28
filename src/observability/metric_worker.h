#pragma once
// 单个 Worker 的运行指标（每 Worker 一个实例，只由所属 Worker 线程调用）：
//   - 每帧写入队列深度/过载/挂起 RPC；
//   - 线程 CPU 占用率、任务速率、帧耗时按 1s 窗口汇总后写入，避免每帧反复抢全局锁。
#include "observability/metric_group.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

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
