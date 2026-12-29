// ============================================================================
// gb.runtime.worker : thread_pool — 抢占式线程池与调度器
//   ThreadPool / ThreadPoolScheduler / ThreadPoolAwaitState /
//   ThreadPoolAwaiter / ScheduleOnThreadPool
// ============================================================================
module;
#include <source_location>
#include <functional>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <future>
#include <string>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <utility>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <stdexcept>

export module gb.runtime.worker : thread_pool;
import :core;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
export {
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
/// 用法示例（Worker 内，经 ThreadPoolScheduler 投递，完成后自动回投 Worker）：
///   ThreadPoolScheduler::Instance()->Dispatch<PathResult>(
///       [start, end]() {
///           // ── 在 ThreadPool 线程上执行 ──
///           return Pathfind(start, end);
///       },
///       [this](PathResult result) {
///           // ── 回到 Worker 线程 ──
///           HandlePathResult(result);
///       });
///
/// 说明：全局单例 ThreadPool::Instance() 已移除 —— 每个进程唯一启用的实例是
/// ThreadPoolScheduler 内嵌的 thread_pool_；直接构造的局部实例只用于单元测试。
///
/// 线程安全：是（可被任何线程调用）；Init/Stop 与并发 Execute 由 lifecycle_mutex_ 串行裁决。
class ThreadPool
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
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!threads_.empty() || stopping_)
            return; // 已初始化或正在停止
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

        running_.store(true, std::memory_order_release);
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
    /// @return true = 已入队（Stop 时会排干）；false = 未启用（size=0）或已 Stop，
    ///         任务被丢弃并计入 discarded 指标，调用方据此决定降级策略。
    ///
    /// 判定与入队在 lifecycle_mutex_ 内完成：Stop 置 running_=false 之后不会再有任何入队，
    /// 入队成功的任务一定在队列里，会被池线程执行或被关闭时的 drain 排干，不会「永久丢失」。
    bool Execute(std::function<void()> task)
    {
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            if (!running_.load(std::memory_order_acquire))
            {
                metrics_.OnDiscarded();
                gb::log::Warn(std::source_location::current(), "ThreadPool not running, discarding task");
                return false;
            }
            const size_t pending = pending_.fetch_add(1, std::memory_order_release) + 1;
            queue_.enqueue(std::move(task));
            metrics_.OnSubmitted(pending);
        }
        WakeOne();
        return true;
    }

    /// 等待所有剩余任务完成并停止线程池。
    void Stop()
    {
        // 串行化并发/重复 Stop：第二个调用方等第一个 join 完成后才返回
        std::lock_guard<std::mutex> serial(stop_mutex_);
        std::vector<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            if (!running_.load(std::memory_order_acquire) && threads_.empty())
                return;
            running_.store(false, std::memory_order_release);
            stopping_ = true;
            threads.swap(threads_);
        }
        WakeAll();
        for (auto& t : threads)
        {
            if (t.joinable())
                t.join();
        }
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            thread_ids_.clear();
            stopping_ = false;
        }
        metrics_.OnStopped();
        gb::log::Info(std::source_location::current(), "ThreadPool stopped");
    }

    /// 当前待处理任务数。
    size_t PendingCount() const { return pending_.load(std::memory_order_acquire); }

    /// 线程池线程数。
    size_t ThreadCount() const
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        return threads_.size();
    }

    /// 当前线程是否为 ThreadPool 线程。
    bool IsThreadPoolThread() const
    {
        // 池线程归属本线程（在任务内调用）时不会与 Stop 的清理并发冲突；
        // 加锁仅用于避免与 Stop 中 thread_ids_.clear() 构成 data race。
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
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
        {
            try
            {
                task();
            }
            catch (const std::exception& e)
            {
                gb::log::Error(std::source_location::current(), "ThreadPool task threw exception: {}", e.what());
            }
            catch (...)
            {
                gb::log::Error(std::source_location::current(), "ThreadPool task threw unknown exception");
            }
        }
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        metrics_.OnExecuted(seconds, pending_.load(std::memory_order_acquire));
    }

    void WaitForTask()
    {
        std::unique_lock<std::mutex> lock(wake_mutex_);
        wake_cv_.wait_for(lock, std::chrono::milliseconds(100),
                          [this]() { return !running_.load(std::memory_order_acquire) ||
                                            pending_.load(std::memory_order_acquire) > 0; });
    }

    void WakeOne()
    {
        // 持 wake_mutex_ 通知，配合 WaitForTask 的谓词检查，避免唤醒落在「判空后、wait 前」窗口
        { std::lock_guard<std::mutex> lock(wake_mutex_); }
        wake_cv_.notify_one();
    }

    void WakeAll()
    {
        { std::lock_guard<std::mutex> lock(wake_mutex_); }
        wake_cv_.notify_all();
    }

    std::atomic<bool>                         running_{false};
    std::atomic<size_t>                       pending_{0};
    /// 生命周期互斥：保护 threads_ / thread_ids_ / stopping_，并裁决 Execute 与 Stop 的先后
    mutable std::mutex                        lifecycle_mutex_;
    /// 串行化 Stop（多次/并发调用时后到者等待前者的 join 完成）
    std::mutex                                stop_mutex_;
    bool                                      stopping_{false};
    std::vector<std::thread>                  threads_;
    std::unordered_set<std::thread::id>       thread_ids_;
    moodycamel::ConcurrentQueue<std::function<void()>> queue_;

    std::mutex                                wake_mutex_;
    std::condition_variable                   wake_cv_;
    gb::metrics::ThreadPoolMetrics            metrics_;
};

} // namespace gb

namespace gb
{

template <typename T>
struct ThreadPoolAwaiter;

/// ThreadPoolScheduler —— 抢占式线程池的统一调度抽象。
///
/// 继承自 async_simple::Executor，可原生与 async_simple 协程库配合使用。
///
/// ┌──────────────────────────────────────────────┐
/// │              ThreadPoolScheduler             │
/// │  (Singleton + async_simple::Executor)        │
/// │                                              │
/// │  + schedule(func)      ← Executor 接口       │
/// │  + Execute(task)       ← 裸执行，不回投      │
/// │  + Dispatch(task,cb)   ← 回调风格            │
/// │  + Post(task)          ← 回投但不关心返回值  │
/// │  + Schedule<T>(task)   ← 协程风格 (Lazy<T>)  │
/// │                                              │
/// │  ┌────────────────────────────────┐          │
/// │  │  ThreadPool (裸执行引擎)       │          │
/// │  │  - N 个专用线程                │          │
/// │  │  - ConcurrentQueue 任务队列    │          │
/// │  └────────────────────────────────┘          │
/// └──────────────────────────────────────────────┘
///
/// 自动回投：
///   Dispatch / Post / Schedule 都会在执行完毕后
///   通过 Worker::Post 把回调/协程恢复投递到发起
///   调用的 Worker 线程。
///
class ThreadPoolScheduler : public Singleton<ThreadPoolScheduler>,
                            public async_simple::Executor
{
public:
    /// 按配置初始化线程池（0 = 不启动，线程数来自 config.yml 的 thread_pool.<服务名>）。
    void Init(uint32_t thread_count = 0)
    {
        thread_pool_.Init(thread_count);
    }

    /// 关闭线程池（等待所有已投递任务完成）。未启动时为空操作。
    void Stop()
    {
        thread_pool_.Stop();
    }

    /// 当前待处理任务数。
    size_t PendingCount() const { return thread_pool_.PendingCount(); }

    /// 当前线程数（0 = 未启用）；关闭流程据此决定是否需要 Drain。
    size_t ThreadCount() const { return thread_pool_.ThreadCount(); }
    bool   Running() const { return thread_pool_.ThreadCount() > 0; }

    // ── 裸执行（不回投）────────────────────────────────

    /// 在 ThreadPool 上执行 task，不保证回投到哪个线程。
    /// 调用者需自行处理线程安全。
    /// @return true = 已入队；false = 线程池未启用或已 Stop（任务未执行）。
    bool Execute(std::function<void()> task)
    {
        return thread_pool_.Execute(std::move(task));
    }

    // ── 回调风格 ───────────────────────────────────────


    /// 在 ThreadPool 上执行重度任务，执行完后自动回投
    /// 到发起调用的 Worker 线程调用 callback。
    ///
    /// @tparam T         任务返回值类型
    /// @param  task      在 ThreadPool 线程上执行的函数
    /// @param  callback  回到 Worker 线程后调用（接收 task 的返回值）
    ///
    /// 用法（在 Worker 线程上调用）：
    ///   ThreadPoolScheduler::Instance()->Dispatch(
    ///       []() -> PathResult { return Pathfind(start, end); },
    ///       [](PathResult r) { HandleResult(r); }
    ///   );
      // 通用模板版本（仅当 T 非 void 时参与重载）
    template <typename T, typename = std::enable_if_t<!std::is_void_v<T>>>
    void Dispatch(std::function<T()> task, std::function<void(T)> callback) {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker) {
            gb::log::Warn(std::source_location::current(), "ThreadPoolScheduler::Dispatch called from non-Worker thread");
            callback(task());
            return;
        }
        // 任务与回调放进共享 Job：入队失败（未启用/已 Stop）时原样内联执行，不静默丢回调
        struct Job
        {
            std::function<T()>      task;
            std::function<void(T)>  cb;
        };
        auto job = std::make_shared<Job>(Job{std::move(task), std::move(callback)});
        const bool queued = thread_pool_.Execute([worker = std::move(worker), job]() mutable {
            T result = job->task();
            auto cb = std::move(job->cb);
            worker->Post([result = std::move(result), cb = std::move(cb)]() mutable {
                cb(std::move(result));
            });
        });
        if (!queued) {
            gb::log::Warn(std::source_location::current(), "ThreadPoolScheduler::Dispatch: ThreadPool not running, running inline");
            T result = job->task();
            if (job->cb) job->cb(std::move(result));
        }
    }

    // void 版本：普通成员函数重载（非模板）
    void Dispatch(std::function<void()> task, std::function<void()> callback) {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker) {
            gb::log::Warn(std::source_location::current(), "ThreadPoolScheduler::Dispatch called from non-Worker thread");
            task();
            if (callback) callback();
            return;
        }
        struct Job
        {
            std::function<void()> task;
            std::function<void()> cb;
        };
        auto job = std::make_shared<Job>(Job{std::move(task), std::move(callback)});
        const bool queued = thread_pool_.Execute([worker = std::move(worker), job]() mutable {
            job->task();
            auto cb = std::move(job->cb);
            worker->Post([cb = std::move(cb)]() mutable {
                if (cb) cb();
            });
        });
        if (!queued) {
            gb::log::Warn(std::source_location::current(), "ThreadPoolScheduler::Dispatch: ThreadPool not running, running inline");
            job->task();
            if (job->cb) job->cb();
        }
    }
    /// 在 ThreadPool 上执行重度任务，执行完后自动回投
    /// 到发起 Worker 线程（不关心返回值）。
    ///
    /// 等价于 Dispatch<void>(task, [](){})。
    void Post(std::function<void()> task)
    {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        auto job    = std::make_shared<std::function<void()>>(std::move(task));
        const bool queued = thread_pool_.Execute([worker, job]() mutable {
            (*job)();
            // 即使没有返回值，也回投一个空回调以确保在 Worker
            // 线程上产生一次帧循环触碰（便于清除线程局部状态）。
            if (worker)
                worker->Post([]() {});
        });
        if (!queued) {
            gb::log::Warn(std::source_location::current(), "ThreadPoolScheduler::Post: ThreadPool not running, running inline");
            (*job)();
            if (worker)
                worker->Post([]() {});
        }
    }

    // ── 协程风格 ───────────────────────────────────────

    /// 返回一个可在 Worker 协程中 co_await 的 Awaiter。
    /// 用法：
    ///   auto result = co_await ThreadPoolScheduler::Instance()->Schedule<int>([]() {
    ///       return HeavyComputation();
    ///   });
    ///   // 回到 Worker 线程
    template <typename T>
    [[nodiscard]] ThreadPoolAwaiter<T> Schedule(std::function<T()> task);

    // ── async_simple::Executor 接口 ─────────────────────

    ThreadPoolScheduler() : async_simple::Executor("thread_pool") {}

    /// 在 ThreadPool 上调度函数执行（Executor 核心接口）。
    /// 语义：在 TP 线程上异步执行 func，由调用者管理协程上下文。
    bool schedule(Func func) override
    {
        return thread_pool_.Execute(std::move(func));
    }

    /// 当前线程是否为 ThreadPool 线程。
    bool currentThreadInExecutor() const override
    {
        return thread_pool_.IsThreadPoolThread();
    }

    /// 返回统计信息（待处理任务数）。
    async_simple::ExecutorStat stat() const override
    {
        async_simple::ExecutorStat s;
        s.pendingTaskCount = thread_pool_.PendingCount();
        return s;
    }

    /// ThreadPool 不提供 IOExecutor。
    async_simple::IOExecutor* getIOExecutor() override
    {
        return nullptr;
    }

private:
    ThreadPool thread_pool_;
};

// ────────────────────────────────────────────────────────
//  协程 Awaiter 实现
// ────────────────────────────────────────────────────────

/// ThreadPool 协程的共享状态。
/// 挂起/完成由单个 gb::Handoff 原子状态机裁决（杜绝双重恢复与丢失唤醒）：
///   - 任务完成时调用 Handoff::TryComplete()，返回 true 才负责回投一次 resume；
///   - await_suspend 调用 Handoff::TrySuspend()，返回 false 表示已完成、不挂起。
template <typename T>
class ThreadPoolAwaitState
{
public:
    using TaskFunc = std::function<T()>;

    explicit ThreadPoolAwaitState(TaskFunc task) :
        task_(std::move(task))
    {
    }

    void Bind(std::coroutine_handle<> handle, WorkerPtr worker)
    {
        handle_ = handle;
        worker_ = std::move(worker);
    }

    /// 在 ThreadPool 上执行，执行完后回投到发起 Worker。
    /// 任务异常（含 void 任务）捕获后保存，由 TakeResult 在 await_resume 处重抛。
    void ExecuteOnPool()
    {
        try
        {
            if constexpr (std::is_void_v<T>)
                task_();
            else
                result_.emplace(task_());
        }
        catch (...)
        {
            exception_ = std::current_exception();
        }
        NotifyCompleted();
    }

    /// 在 await_suspend 中调用。返回 true 表示协程需要挂起，
    /// false 表示任务已经完成不需要挂起。
    bool TrySuspend() noexcept { return handoff_.TrySuspend(); }

    T TakeResult()
    {
        if (exception_)
            std::rethrow_exception(exception_);
        if constexpr (!std::is_void_v<T>)
        {
            return std::move(*result_);
        }
    }

private:
    void NotifyCompleted()
    {
        if (!handoff_.TryComplete())
            return; // 尚未挂起（await_suspend 会看到已完成），或已完成过

        auto h = handle_;
        auto w = std::move(worker_);
        if (w && w->Post([h]() { h.resume(); }))
            return;
        gb::log::Error(std::source_location::current(),
            "ThreadPoolAwaiter: 回投发起 Worker 失败（Worker 已关停或队列过载），改为任务线程内联恢复协程");
        h.resume();
    }

private:
    TaskFunc                     task_;
    std::optional<T>             result_{};
    std::exception_ptr           exception_{};
    std::coroutine_handle<>      handle_{};
    WorkerPtr                    worker_;
    gb::Handoff                  handoff_;
};

/// ThreadPool 协程可等待对象。
/// 用法：co_await ThreadPoolAwaiter<T>(lambda)
template <typename T>
struct ThreadPoolAwaiter
{
    using state_type = ThreadPoolAwaitState<T>;

    explicit ThreadPoolAwaiter(typename state_type::TaskFunc task) :
        state_(std::make_shared<state_type>(std::move(task)))
    {
    }

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            gb::log::Error(std::source_location::current(), "ThreadPoolAwaiter used outside of Worker thread, running inline");
            state_->Bind(handle, WorkerPtr{});
            state_->ExecuteOnPool();
            return false;
        }
        state_->Bind(handle, worker);
        if (!ThreadPoolScheduler::Instance()->Execute([state = state_]() {
                state->ExecuteOnPool();
            }))
        {
            // 线程池未启用（thread_pool.<服务名> 为 0）或已 Stop：
            // 快速失败，避免协程永久挂起（异常在 co_await 处传播）。
            throw std::runtime_error(
                "ThreadPoolAwaiter: 线程池未启用或已停止，Schedule<T> 无法挂起（检查 config.yml thread_pool.<服务名>）");
        }
        return state_->TrySuspend();
    }

    T await_resume() { return state_->TakeResult(); }

private:
    std::shared_ptr<state_type> state_;
};

// ── Schedule 模板方法实现（必须跟在 Awaiter 定义之后）──

template <typename T>
inline ThreadPoolAwaiter<T> ThreadPoolScheduler::Schedule(std::function<T()> task)
{
    return ThreadPoolAwaiter<T>{std::move(task)};
}

/// 自由函数风格的 ScheduleOnThreadPool（向下兼容）。
/// 内部通过 ThreadPoolScheduler 调度。
template <typename T>
inline async_simple::coro::Lazy<T> ScheduleOnThreadPool(std::function<T()> task)
{
    co_return co_await ThreadPoolAwaiter<T>{std::move(task)};
}

} // namespace gb
} // export
