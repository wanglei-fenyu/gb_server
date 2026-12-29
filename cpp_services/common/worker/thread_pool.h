#pragma once
#include "misc/singleton.h"
#include <concurrentqueue.h>
#include "log/log.h"
#include "observability/metric_thread_pool.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace gb
{

/// 抢占式线程池 —— 用于执行不应阻塞 Worker 帧循环的重度任务
///（寻路、AI 批量计算、大包序列化、数据库查询等）。
///
/// 与 Worker 线程的关系：
///   - Worker 线程跑游戏逻辑（低延迟、帧率敏感）
///   - ThreadPool 线程跑重度计算（允许数十毫秒）
///   - 任务执行完后通过 Worker::Post 回到 Worker 线程
///
/// 用法示例（Worker 内）：
///   ThreadPool::Instance()->Execute([this]() {
///       // ── 在 ThreadPool 线程上执行 ──
///       auto result = Pathfind(start, end);
///
///       // 不能直接写 Worker 成员，回投到 Worker 线程
///       WorkerManager::Instance()->GetCurWorker()->Post([result]() {
///           // ── 回到 Worker 线程 ──
///           HandlePathResult(result);
///       });
///   });
///
/// 线程安全：是（可被任何线程调用）。
class ThreadPool : public Singleton<ThreadPool>
{
public:
    ThreadPool() = default;
    /// 单测可注入隔离 Registry，避免污染进程全局指标。
    explicit ThreadPool(gb::metrics::Registry& reg) : metrics_(reg) {}
    ~ThreadPool() { Stop(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    /// 按配置初始化线程池。
    /// @param thread_count  线程数，0 = 不启动（整个进程不创建线程池线程），范围 0..64。
    /// 线程数由 config.yml 的 thread_pool.<服务名> 决定（按服务配置），启动时一次性确定，不支持运行中热改。
    void Init(size_t thread_count = 0)
    {
        if (!threads_.empty())
            return; // 已初始化
        if (thread_count == 0)
        {
            metrics_.OnStarted(0); // 明确记录「未启用」，Prometheus 上能看到 0
            gb::log::Info(std::source_location::current(), "ThreadPool disabled by config (0 threads), no thread created");
            return;
        }
        if (thread_count > kMaxThreads)
        {
            gb::log::Warn(std::source_location::current(), "ThreadPool size {} exceeds max {}, clamped", thread_count, kMaxThreads);
            thread_count = kMaxThreads;
        }

        running_ = true;
        thread_ids_.reserve(thread_count);
        for (size_t i = 0; i < thread_count; ++i)
        {
            threads_.emplace_back([this, i]() {
                gb::log::Info(std::source_location::current(), "ThreadPool worker {} started", i);
                WorkerLoop();
                gb::log::Info(std::source_location::current(), "ThreadPool worker {} stopped", i);
            });
            thread_ids_.insert(threads_.back().get_id());
        }
        metrics_.OnStarted(thread_count);
        gb::log::Info(std::source_location::current(), "ThreadPool initialized with {} threads", thread_count);
    }

    /// 投递一个任务到线程池。
    /// task 会在任意一个线程池线程上异步执行；未启用（size=0）或已 Stop 时丢弃并计数。
    void Execute(std::function<void()> task)
    {
        if (!running_)
        {
            metrics_.OnDiscarded();
            gb::log::Warn(std::source_location::current(), "ThreadPool not running, discarding task");
            return;
        }
        const size_t pending = pending_.fetch_add(1, std::memory_order_release) + 1;
        queue_.enqueue(std::move(task));
        metrics_.OnSubmitted(pending);
        WakeOne();
    }

    /// 等待所有剩余任务完成并停止线程池。
    void Stop()
    {
        if (!running_)
            return;
        running_ = false;
        WakeAll();
        for (auto& t : threads_)
        {
            if (t.joinable())
                t.join();
        }
        threads_.clear();
        thread_ids_.clear();
        metrics_.OnStopped();
        gb::log::Info(std::source_location::current(), "ThreadPool stopped");
    }

    /// 当前待处理任务数。
    size_t PendingCount() const { return pending_.load(std::memory_order_acquire); }

    /// 线程池线程数。
    size_t ThreadCount() const { return threads_.size(); }

    /// 当前线程是否为 ThreadPool 线程。
    bool IsThreadPoolThread() const
    {
        auto id = std::this_thread::get_id();
        return thread_ids_.find(id) != thread_ids_.end();
    }

private:
    /// 与 config.yml 的 worker 段同口径：单进程线程池线程数上限 64。
    static constexpr size_t kMaxThreads = 64;

    void WorkerLoop()
    {
        while (running_)
        {
            std::function<void()> task;
            if (queue_.try_dequeue(task))
            {
                pending_.fetch_sub(1, std::memory_order_acquire);
                RunTask(task);
                continue;
            }
            // 空队列 —— 等待唤醒
            WaitForTask();
        }

        // 关闭后执行剩余任务（drain，同样计入 executed / pending 指标）
        std::function<void()> task;
        while (queue_.try_dequeue(task))
        {
            if (pending_.load(std::memory_order_acquire) > 0)
                pending_.fetch_sub(1, std::memory_order_acquire);
            RunTask(task);
        }
    }

    void RunTask(std::function<void()>& task)
    {
        const auto start = std::chrono::steady_clock::now();
        if (task)
            task();
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        metrics_.OnExecuted(seconds, pending_.load(std::memory_order_acquire));
    }

    void WaitForTask()
    {
        std::unique_lock<std::mutex> lock(wake_mutex_);
        wake_cv_.wait_for(lock, std::chrono::milliseconds(100),
                          [this]() { return !running_ || pending_.load(std::memory_order_acquire) > 0; });
    }

    void WakeOne()
    {
        wake_cv_.notify_one();
    }

    void WakeAll()
    {
        wake_cv_.notify_all();
    }

    std::atomic<bool>                         running_{false};
    std::atomic<size_t>                       pending_{0};
    std::vector<std::thread>                  threads_;
    std::unordered_set<std::thread::id>       thread_ids_;
    moodycamel::ConcurrentQueue<std::function<void()>> queue_;

    std::mutex                                wake_mutex_;
    std::condition_variable                   wake_cv_;
    gb::metrics::ThreadPoolMetrics            metrics_;
};

} // namespace gb
