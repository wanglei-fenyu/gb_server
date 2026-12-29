module;
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <utility>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include <cstdlib>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.metrics;

namespace gb::metrics
{

namespace
{

uint64_t CurrentThreadCpuTimeNsImpl()
{
#if defined(_WIN32)
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!::GetThreadTimes(::GetCurrentThread(), &creation, &exit, &kernel, &user))
        return 0;
    ULARGE_INTEGER k{}, u{};
    k.LowPart  = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart  = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    // FILETIME 单位为 100ns
    return (k.QuadPart + u.QuadPart) * 100ULL;
#else
    timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

} // namespace

uint64_t WorkerMetrics::CurrentThreadCpuTimeNs()
{
    return CurrentThreadCpuTimeNsImpl();
}

WorkerMetrics::WorkerMetrics(std::string worker_label, Registry& reg)
    : MetricGroup(reg)
    , worker_label_(std::move(worker_label))
{
    Help("gb_worker_queue_depth", "Current number of tasks queued on a worker.");
    Help("gb_worker_overloaded", "Whether a worker is in backpressure overload (1=yes).");
    Help("gb_worker_pending_rpcs", "Current pending RPC calls awaiting response on a worker.");
    Help("gb_worker_cpu_percent",
         "Thread CPU usage percent of a worker over the last 1s window (0-100).");
    Help("gb_worker_tasks_per_second", "Tasks processed per second by a worker over the last 1s window.");
    Help("gb_worker_frame_avg_ms", "Average ProcessFrame duration in milliseconds over the last 1s window.");
    Help("gb_worker_frame_max_ms", "Max ProcessFrame duration in milliseconds over the last 1s window.");
}

void WorkerMetrics::SampleFrame(size_t queue_depth, bool overloaded, size_t pending_rpcs, double frame_ms)
{
    const auto now = std::chrono::steady_clock::now();
    const std::initializer_list<Label> labels = {{"worker", worker_label_}};

    reg_.SetGauge("gb_worker_queue_depth", labels, static_cast<double>(queue_depth));
    reg_.SetGauge("gb_worker_overloaded", labels, overloaded ? 1.0 : 0.0);
    reg_.SetGauge("gb_worker_pending_rpcs", labels, static_cast<double>(pending_rpcs));

    ++frames_in_window_;
    frame_ms_sum_ += frame_ms;
    frame_ms_max_ = std::max(frame_ms_max_, frame_ms);

    const uint64_t cpu_ns = CurrentThreadCpuTimeNs();
    if (window_start_ == std::chrono::steady_clock::time_point::min())
    {
        window_start_ = now;
        last_cpu_ns_  = cpu_ns;
        return;
    }

    const auto window_elapsed = now - window_start_;
    if (window_elapsed < std::chrono::seconds(1))
        return;

    const double wall_sec = std::chrono::duration<double>(window_elapsed).count();
    const double cpu_delta_sec =
        cpu_ns > last_cpu_ns_ ? static_cast<double>(cpu_ns - last_cpu_ns_) / 1e9 : 0.0;
    const double cpu_percent = wall_sec > 0.0
        ? std::clamp(cpu_delta_sec / wall_sec * 100.0, 0.0, 100.0)
        : 0.0;

    reg_.SetGauge("gb_worker_cpu_percent", labels, cpu_percent);
    reg_.SetGauge("gb_worker_tasks_per_second", labels, tasks_in_window_ / wall_sec);
    reg_.SetGauge("gb_worker_frame_avg_ms", labels,
                  frames_in_window_ > 0 ? frame_ms_sum_ / static_cast<double>(frames_in_window_) : 0.0);
    reg_.SetGauge("gb_worker_frame_max_ms", labels, frame_ms_max_);

    window_start_     = now;
    last_cpu_ns_      = cpu_ns;
    tasks_in_window_  = 0;
    frames_in_window_ = 0;
    frame_ms_sum_     = 0.0;
    frame_ms_max_     = 0.0;
}

} // namespace gb::metrics
