// ============================================================================
// gb.runtime.worker — 头文件合并模块（S7）
// 源：common/worker/worker_logic_interface.h, common/worker/service_worker_type.h, common/worker/sharding.h, common/worker/thread_pool.h, common/worker/worker.h, common/worker/worker_manager.h, common/worker/worker_executor.h, common/worker/thread_pool_scheduler.h, common/script/lua_reload.h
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

export module gb.runtime.worker;
export import gb.base.define;
export import gb.base.handoff;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.base.timer;
export import gb.script.core;
export {
namespace gb
{
	struct IWorkerLogic
	{
		virtual ~IWorkerLogic() = default;
		virtual int OnStartup() = 0;
		virtual int OnUpdate(float elapsed) = 0;
		virtual int OnTick(float elapsed) = 0;
		virtual int OnCleanup() = 0;
	};

}

namespace gb
{

/// 业务 Worker 类型 —— 用于 RouteTable 和 Worker 自身的类型标记。
/// 通过 MessageType % 10000 映射（旧路由）或显式绑定（实体路由）。
enum ServiceWorkerType : uint8_t
{
    SWT_Normal     = 0,
    SWT_AI         = 1,
    SWT_Navigation = 2,
    SWT_Count
};

} // namespace gb

// ============================================================================
// common/worker/sharding.h — 多逻辑 Worker 分片约定的公共定义
//
// 所有 C++ 服务共用同一套约定（不依赖具体服务）：
//   - 每个服务进程按 config.yml 的 worker.<service> 创建 N 个 Normal Worker
//     （默认 1，范围 1..64），Worker 下标 1..N；主线程 Worker 下标 0 只处理
//     user_unique_id == 0 的系统消息与框架任务。
//   - 分片编号（shard）从 0 开始，对应 Worker 下标 shard + 1。
//   - 同一个 key（玩家 ID / 实体 ID）经 ShardIndexOf 始终落到同一片，
//     业务状态按片独立持有，热路径无需加锁。
// ============================================================================

namespace gb
{

/// 单个服务允许的最大 Normal Worker 数（与 config.yml worker 段校验一致）。
inline constexpr size_t kMaxShardWorkers = 64;
/// 槽位数：0 = 主线程槽位，1..64 = Normal Worker 槽位（用于处理器表/订阅槽位）。
inline constexpr size_t kMaxWorkerSlots = kMaxShardWorkers + 1;

/// 按 key 计算分片编号（0..count-1）；count == 0 时返回 0。
inline size_t ShardIndexOf(uint64_t key, size_t count)
{
    return count == 0 ? 0 : static_cast<size_t>(key % count);
}

/// 按 key 计算归属的 Worker 下标（1..count，与 Worker::GetIndex() 一致）。
/// count == 0（没有 Normal Worker）返回 0，表示主线程 Worker。
inline size_t ShardWorkerIndex(uint64_t key, size_t count)
{
    return count == 0 ? 0 : ShardIndexOf(key, count) + 1;
}

/// 每片一个业务对象的分片集合：每片独立持有状态模块，只有所属 Worker 线程访问。
template<typename T>
class ShardSet
{
public:
    using Factory = std::function<std::shared_ptr<T>(size_t shard, size_t count)>;

    ShardSet() = default;

    /// 构造 count 片；factory(shard, count) 为每片创建独立对象。
    void Build(size_t count, Factory factory)
    {
        shards_.clear();
        shards_.reserve(count);
        for (size_t i = 0; i < count; ++i)
            shards_.push_back(factory ? factory(i, count) : nullptr);
    }

    size_t Size() const { return shards_.size(); }
    bool   Empty() const { return shards_.empty(); }

    /// 按分片编号（0-based）取。
    std::shared_ptr<T> At(size_t shard) const
    {
        return shard < shards_.size() ? shards_[shard] : nullptr;
    }

    /// 按 Worker 下标（1..N；0 表示主线程）取；主线程或越界返回 nullptr。
    std::shared_ptr<T> AtWorkerIndex(size_t worker_index) const
    {
        return worker_index == 0 ? nullptr : At(worker_index - 1);
    }

    /// 遍历所有分片（跳过空片）。
    template<typename Fn>
    void ForEach(Fn&& fn) const
    {
        for (auto& shard : shards_)
        {
            if (shard)
                fn(shard);
        }
    }

    void Clear() { shards_.clear(); }

private:
    std::vector<std::shared_ptr<T>> shards_;
};

} // namespace gb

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
class WorkerExecutor;
class GbAsyncExecutor;

class Worker : public std::enable_shared_from_this<Worker>
{
	using ScriptPtr = std::shared_ptr<Script>;
public:
	enum class WorkerType
	{
		NORMAL,
		MAIN
	};

public:
	Worker(WorkerType type = WorkerType::NORMAL);
	virtual ~Worker();
public:
    void Init(uint32_t id, size_t index);
    /// 设置业务 Worker 类型（Normal/AI/Navigation），CreateWorker 时自动设置
    void SetServiceType(ServiceWorkerType st) { service_type_ = st; }
    ServiceWorkerType GetServiceType() const { return service_type_; }
    void SetWorkerLogic(std::shared_ptr<IWorkerLogic> worker_logic);
    void OnStart();
	void Run();
	void ProcessFrame(float elapsed);
	void Stop();

public:
    virtual int OnStartup();
    virtual int OnUpdate(float elapsed);
    virtual int OnTick(float elapsed);
    virtual int OnCleanup();
public:
	bool Post(const std::function<void(void)>& handler);
    bool Post(std::function<void(void)>&& handler);
    /// 在本 Worker 线程同步执行 fn（已在目标线程则直接执行）；启动阶段用于
    /// 让各 Worker 在自己的线程里跑 OnStartup / 注册监听与订阅。
    bool InvokeSync(std::function<void()> fn);
public:
	ScriptPtr GetScript() { return scriptPtr_; }
	/// 当前 Lua 脚本代（每次成功热重载 +1），用于标记本代脚本注册的定时器
	uint64_t GetLuaGeneration() const { return lua_generation_; }
	/// 热重载（必须在所属 Worker 线程执行，由 LuaReloadManager 调度）。
	/// 成功返回 true 并切换到新脚本；失败保持旧脚本继续服务并写 err。
	bool ReloadLua(const std::string& fingerprint, const std::map<std::string, std::string>& files, std::string& err);
	uint32_t GetWorkerId();
    uint32_t GetIndex();
	WorkerType GetType() const { return worker_type_; }
	bool IsMainWorker() const { return worker_type_ == WorkerType::MAIN; }

public:
    /// 设置帧率（默认 60fps）
    void SetFrameRate(int fps);

public:
    std::unique_ptr<TimerManager>& GetTimerManager();
    std::shared_ptr<WorkerExecutor> GetExecutor() const;
    async_simple::Executor* getAsyncSimpleExecutor() const;

public:
    /// 进入关闭模式：停止接受新任务，处理待处理任务
    void EnterShutdownMode();
    bool CleanupInWorkerThread(int timeout_ms = -1);
    
    /// 检查worker是否处于关闭模式
    bool IsShuttingDown() const { return shutting_down_.load(); }
    
    /// 获取待处理任务数
    size_t GetPendingTaskCount() const { return events_.size_approx(); }

    /// 背压：队列是否处于高水位过载状态
    /// 过载 = 队列任务数 >= high_watermark_；恢复 = 排干后 < low_watermark_
    /// 投递端（如 NetworkManager::Dispatch）据此拒绝新任务，并联动连接层停读
    bool IsOverloaded() const { return overloaded_.load(); }

    /// 设置背压阈值（默认为 4096/2048，硬上限固定为阈值的 4 倍）
    void SetBackpressureThresholds(size_t high_watermark, size_t low_watermark);

    /// 设置过载恢复回调：队列从过载恢复健康时触发（用于恢复被背压暂停的连接）
    /// 回调在 Worker 帧循环（排干后）执行，须快速返回
    void SetRecoveredCallback(std::function<void()> cb) { recovered_callback_ = std::move(cb); }

    /// 尝试从事件队列取一个任务（被 App::ProcessMainThreadEvents / WaitForMainWorker 用来 drain main_worker 的事件）
    bool TryDequeueEvent(std::function<void(void)>& task) { return events_.try_dequeue(task); }

    /// 主线程专用：等待到帧结束或被事件唤醒（配合 EnqueueTask 的 notify_one）
    /// @param duration 最长等待时长；有事件入队时立即返回
    /// @return true 表示被事件唤醒（队列非空）
    bool WaitForFrame(std::chrono::milliseconds duration);

    /// 唤醒等待中的帧循环（用于 App::Stop 加速退出）
    void WakeUp();

public:
    /// 每个worker的RPC序列计数器——无锁，线程本地所有权
    uint32_t AllocRpcSeq();
    /// 挂起 RPC 表按类型擦除存储（shared_ptr<void>），避免 worker 反向依赖 rpc 模块；
    /// 调用方在 rpc 侧转回 RpcCallPtr。
    void     StorePendingRpc(uint32_t local_seq, std::shared_ptr<void> call);
    std::shared_ptr<void> TakePendingRpc(uint32_t local_seq);

private:
    void InitLua();
    /// 当前 Worker 对应的入口脚本：普通 Worker 用业务入口 entry（server/<service>/main.lua），
    /// 主线程 Worker 用 main_entry（缺省 common/main_worker.lua，可经 lua.main_entry 外部切换）。
    std::string ResolveEntry() const;
    /// 按运行模式初始化 Lua 状态（沙箱/完整库）、绑定 C++ 桥并执行入口脚本（config.lua.entry）
    bool SetupScript(const std::shared_ptr<Script>& target, const std::string& main_content, std::string& err);
    /// 调用 Lua 可选钩子（OnHotLeave / OnHotEnter）；不存在返回 true
    static bool RunLuaHook(Script& script, const char* hook_name, std::string* err);
    bool EnqueueTask(std::function<void(void)>&& handler, bool force);

private:
	ScriptPtr	scriptPtr_;
	/// 保留退役的旧 Lua 状态，避免异步回调/注册残留出现悬空 lua_State（最多保留 kMaxRetiredScripts 个）
	struct RetiredScript
	{
		std::shared_ptr<Script> script;
		std::chrono::steady_clock::time_point retired_at;
	};
	std::vector<RetiredScript> retired_scripts_;
	static constexpr size_t kMaxRetiredScripts = 8;
	/// Lua 脚本代：初始 1；热重载成功切换后 +1
	uint64_t    lua_generation_ = 1;
	WorkerType worker_type_;
    ServiceWorkerType service_type_{SWT_Normal};
    uint32_t index_ = 0;
    uint32_t thread_id_ = 0;
    /// index_ 的字符串形式（Init 时生成，供 worker 维度指标标签复用，避免每帧分配）
    std::string index_label_;
	moodycamel::ConcurrentQueue<std::function<void(void)>> events_;
    std::unique_ptr<TimerManager> timer_manager_;
	std::atomic<bool> runing_ = false;
    std::atomic<bool> shutting_down_ = false;
    std::atomic<bool> cleanup_done_{false};
    std::mutex event_mutex_;
    std::condition_variable event_cv_;
    /// 入队标志：EnqueueTask 在 enqueue 后置位（release），
    /// 帧循环 wait 谓词消费（exchange + acquire）。
    /// 作用：消除 notify 丢失——即使 notify_one 落在目标 worker 未等待的窗口，
    /// 谓词也能在下一轮 wait 前发现队列非空，避免睡满一帧。
    std::atomic<bool> event_pending_{false};

    std::shared_ptr<IWorkerLogic> worker_logic_;
    std::shared_ptr<WorkerExecutor> executor_;
    std::shared_ptr<GbAsyncExecutor> async_executor_;
    std::atomic<uint32_t> rpc_seq_counter_{1};

    /// 帧时长（默认 33ms ≈ 30fps）
    std::chrono::milliseconds frame_duration_{33};

    /// 当前 Worker 的待处理 RPC 调用映射（类型擦除，见 StorePendingRpc）
    /// 从 thread_local 迁移为成员变量，为线程池做准备
    std::unordered_map<uint32_t, std::shared_ptr<void>> pending_rpcs_;

    /// tick 累计器（毫秒，浮点避免整数截断误差）：恒定帧时长节拍，不受事件唤醒影响
    float tick_accum_ms_ = 0.0f;
    /// 上次 tick 触发时刻：OnTick 的 elapsed = 两次 tick 调用的真实间隔
    std::chrono::steady_clock::time_point last_tick_time_{std::chrono::steady_clock::now()};
    /// spiral 保护：单圈最多补多少次 tick，超限丢弃积压，防止死亡螺旋
    static constexpr int kMaxTicksPerFrame = 4;

    /// ── 背压（Backpressure）──
    /// 队列过载标志：投递端检查后拒绝新任务，避免队列无界增长
    std::atomic<bool> overloaded_{false};
    /// 高水位：入队后队列长度 >= 此值标记过载
    size_t high_watermark_ = 4096;
    /// 低水位：过载后排干到 < 此值才恢复健康（滞回，防止抖动）
    size_t low_watermark_ = 2048;
    /// 硬上限：队列绝对上限，超过直接拒绝入队（L4 兜底，防内存爆炸）
    static constexpr size_t kHardQueueLimit = 16384;
    /// 过载恢复回调（在 Worker 帧循环排干后调用）
    std::function<void()> recovered_callback_;

    /// 本 Worker 专属的运行指标采集器（Init 时按 index_label_ 创建，仅所属线程访问）
    std::unique_ptr<metrics::WorkerMetrics> metrics_;
};

using WorkerPtr = std::shared_ptr<Worker>;
using WorkerWeakPtr = std::weak_ptr<Worker>;
}

namespace gb
{
	class WorkerManager :public Singleton<WorkerManager>
	{
    public:
		WorkerManager();
		~WorkerManager();
        void InitMainWorker();
        WorkerPtr GetMainWorker() const;
        /// 创建 Normal Worker。
        /// @param worker_logic  工作逻辑
        /// @param service_type  业务类型（SWT_Normal / SWT_AI / SWT_Navigation 等）
        WorkerPtr CreateWorker(std::shared_ptr<IWorkerLogic> worker_logic,
                               ServiceWorkerType service_type = SWT_Normal);

        size_t Size() const;
        WorkerPtr GetWorker(size_t index) const;
        WorkerPtr GetCurWorker() const;
        /// 清掉当前线程的 Worker 上下文（测试套件隔离用：Lua 单测初始化 main worker
        /// 会把测试线程标记成 main worker，导致后续「无 Worker 回退 inline」用例误判）。
        void ClearCurrentWorker() const;

        /// 测试收尾：主动释放 main worker（及其 Lua state），避免进程静态析构期
        /// Lua 状态与全局单例的析构顺序不确定。仅用于测试进程退出前。
        void ShutdownMainWorker();
        /// 当前线程所属 Worker 的下标（主线程/未归属为 0），注册处理器/订阅时定位槽位。
        size_t    CurrentWorkerIndex() const;
        std::vector<std::thread>& GetThreads();
        std::vector<WorkerPtr>&   GetWorkers();
        bool                      PostToWorker(size_t index, const std::function<void()>& handler) const;
        bool                      PostToWorker(size_t index, std::function<void()>&& handler) const;
        bool                      PostToMain(const std::function<void()>& handler) const;
        bool                      PostToMain(std::function<void()>&& handler) const;
        bool                      IsMainThread() const;
        void                      BroadcastToWorkers(const std::function<void(const WorkerPtr&)>& dispatcher);

        /// 已创建的 Normal Worker 数量（不含 main worker）。
        size_t                    NormalWorkerCount() const;
        /// 按 key 的默认分片哈希计算归属的 Normal Worker 下标（1..N）。
        /// 与 Router::Stateless 默认 hash 规则一致（key % N）；没有 Normal Worker 返回 0。
        size_t                    ShardWorkerIndex(uint64_t key) const;

        /// 停止所有普通 worker 并等待线程退出（worker 线程内排干队列并执行 OnCleanup）。
        /// 主 worker 运行在主线程，不在此 join；可重复调用。
        void                      StopAndJoinWorkers();
    private:
        WorkerPtr                                     main_worker_;
        std::vector<WorkerPtr>                        workers;
        /// 已创建的 Normal Worker 数量（热路径只读，避免分片投递时加锁）
        std::atomic<size_t>                           normal_worker_count_{0};
        std::vector<std::thread>                      worker_threads;
        std::thread::id                               main_thread_id_;
        mutable std::mutex                            mutex_;
	};


}

namespace gb
{

class WorkerExecutor;

class GbAsyncExecutor : public async_simple::Executor
{
public:
    explicit GbAsyncExecutor(const std::shared_ptr<WorkerExecutor>& owner) :
        async_simple::Executor("gb_executor"), executor_(owner)
    {
    }

    bool schedule(Func func) override;
    bool currentThreadInExecutor() const override;
    async_simple::ExecutorStat stat() const override { return {}; }
    async_simple::IOExecutor*  getIOExecutor() override { return nullptr; }

private:
    std::weak_ptr<WorkerExecutor> executor_{};
};

class WorkerExecutor
{
public:
    using Func = std::function<void()>;

    WorkerExecutor() = default;
    WorkerExecutor(WorkerWeakPtr worker, bool inline_fallback = true) :
        worker_(std::move(worker)), inline_fallback_(inline_fallback)
    {
    }
    WorkerExecutor(std::function<void(Func)> dispatch, std::function<bool()> in_executor, bool inline_fallback = true) :
        dispatch_(std::move(dispatch)),
        in_executor_(std::move(in_executor)),
        inline_fallback_(inline_fallback)
    {
    }

    WorkerExecutor(const WorkerExecutor&) = default;
    WorkerExecutor& operator=(const WorkerExecutor&) = default;
    WorkerExecutor(WorkerExecutor&&) noexcept = default;
    WorkerExecutor& operator=(WorkerExecutor&&) noexcept = default;

    static WorkerExecutor Main(bool inline_fallback = true)
    {
        auto main_worker = WorkerManager::Instance()->GetMainWorker();
        if (main_worker)
            return WorkerExecutor(main_worker, inline_fallback);
        return WorkerExecutor(
            [](Func fn) { WorkerManager::Instance()->PostToMain(std::move(fn)); },
            []() { return WorkerManager::Instance()->IsMainThread(); },
            inline_fallback);
    }

    static WorkerExecutor Current(bool inline_fallback = true)
    {
        return WorkerExecutor(WorkerManager::Instance()->GetCurWorker(), inline_fallback);
    }

    static WorkerExecutor Worker(WorkerWeakPtr worker, bool inline_fallback = true)
    {
        return WorkerExecutor(std::move(worker), inline_fallback);
    }

    bool HasWorker() const
    {
        return !worker_.expired();
    }

    bool IsCurrent() const
    {
        auto worker = worker_.lock();
        if (worker)
        {
            auto current = WorkerManager::Instance()->GetCurWorker();
            return current && current->GetIndex() == worker->GetIndex();
        }
        if (in_executor_)
            return in_executor_();
        return false;
    }

    bool schedule(Func fn)
    {
        return Dispatch(std::move(fn));
    }

    bool currentThreadInExecutor() const
    {
        return IsCurrent();
    }

    bool Dispatch(Func fn) const
    {
        if (!fn)
            return false;

        auto worker = worker_.lock();
        if (worker)
        {
            if (IsCurrent())
            {
                fn();
                return true;
            }
            // 背压 L1：目标 Worker 队列过载，拒绝投递
            // 调用方（NetworkManager::Dispatch）据此联动来源连接停读，把负载传导回客户端
            if (worker->IsOverloaded())
                return false;
            return worker->Post(std::move(fn));
        }
        if (dispatch_)
        {
            if (IsCurrent())
            {
                fn();
                return true;
            }
            dispatch_(std::move(fn));
            return true;
        }
        if (inline_fallback_)
        {
            // 兜底路径：目标 Worker 已失效且无自定义投递器 —— 只应出现在未接入 Worker 的
            // 单测/离线工具里；生产中走到这里说明回调会落在错误线程（如 IO/中间件线程），
            // 打 Error 日志便于暴露误用（不 assert：单测与默认构造依赖该兜底）。
            gb::log::Error(std::source_location::current(),
                "WorkerExecutor::Dispatch: 目标 Worker 不存在或已失效，回退到调用线程内联执行（inline_fallback）");
            fn();
            return true;
        }
        return false;
    }

private:
    WorkerWeakPtr worker_;
    std::function<void(Func)> dispatch_;
    std::function<bool()>     in_executor_;
    bool                      inline_fallback_{true};
};

inline bool GbAsyncExecutor::schedule(Func func)
{
    auto executor = executor_.lock();
    return executor ? executor->Dispatch(std::move(func)) : false;
}

inline bool GbAsyncExecutor::currentThreadInExecutor() const
{
    auto executor = executor_.lock();
    return executor ? executor->IsCurrent() : false;
}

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

// Lua 热重载：源文件直改 + 内容指纹 + 预检编译 + 逐 Worker 帧边界切换 + 回滚。
//
// 触发方式：
//   - debug：watcher 轮询 script/ 目录（去抖后自动 Reload）
//   - release：关闭 watch，仅通过 admin GM 命令 POST /admin/lua/reload | rollback 触发
//
// 约定：
//   - 线上脚本仍直接修改原 script/ 目录（无版本目录/无 manifest）；
//   - 每次加载成功后在内存保留 last-good 快照，rollback 可切回上一份成功版本；
//   - 新版本失败（预检或入口脚本执行出错）时不切换任何 Worker，旧版本继续服务。

namespace gb::lua_reload
{

struct Config
{
    bool        watch          = false;
    int         watch_interval_ms = 500;
    int         debounce_ms    = 400;
    bool        debug          = false; ///< 开放完整标准库 + LuaPanda 调试器（仅开发）
    std::string script_root;            ///< 脚本根目录（解析后的绝对/相对路径）
    std::string entry = "main.lua";     ///< 普通 Worker 业务入口（相对 script_root，/ 分隔）
    /// 主线程（Main Worker）入口，缺省所有服务共用 common/main_worker.lua；
    /// 可由 config.yml 的 lua.main_entry 外部指定，随时切换（留空回到缺省）。
    std::string main_entry = "common/main_worker.lua";
};

/// 进程级 Lua 配置（懒加载自 config.yml 的 lua.*；缺省按构建模式）。
const Config& GetConfig();

/// 按 Worker 类型解析入口脚本相对路径（/ 分隔）：
///   - 主线程（Main Worker）：cfg.main_entry，空时回退 common/main_worker.lua；
///   - 普通 Worker：cfg.entry。
std::string ResolveWorkerEntry(const Config& cfg, bool is_main_worker);

/// 设置当前服务名（db/game/login/gateway），用于缺省推导入口 server/<name>/main.lua。
/// 必须在首次 GetConfig() 之前调用（ServerApp 构造期间）；配置已加载后调用不生效。
void SetServiceName(const std::string& name);

/// 测试用：覆盖配置（不触发 watcher）。
void OverrideConfigForTest(const Config& cfg);

struct Snapshot
{
    std::string                        fingerprint; ///< 全量内容 sha256
    std::map<std::string, std::string> files;      ///< 相对路径（/ 分隔）-> 内容

    /// 日志/指标中展示的短版本：src#xxxxxxxx
    std::string ShortVersion() const;
};

using SnapshotPtr = std::shared_ptr<const Snapshot>;

/// 递归扫描脚本根目录下全部 .lua，生成内容指纹快照。失败返回 false 并写 err。
bool ScanScripts(const std::string& root, Snapshot& out, std::string& err);

/// 在临时 Lua 状态中把快照内全部 .lua 编译一遍（不执行），检查语法/字节码。
bool CompileSnapshot(const Snapshot& snap, std::string& err);

struct WorkerOutcome
{
    uint32_t    worker = 0;
    bool        ok     = false;
    std::string error;
};

struct ReloadResult
{
    bool                       ok     = false;
    bool                       dry_run = false;
    std::string                from;
    std::string                to;
    std::string                error;
    std::vector<WorkerOutcome> workers;
};

struct Status
{
    std::string current;
    std::string last_good;
    bool        watch = false;
    std::string last_action;
    std::string last_result;
    std::string last_time;
};

class LuaReloadManager
{
public:
    static LuaReloadManager& Instance();

    /// 启动 watcher 线程（仅 watch=true 时生效；幂等）。
    void StartWatcher();
    /// 停止 watcher 线程（幂等）。
    void StopWatcher();

    /// 重新加载当前 script/ 目录内容到所有（或指定）Worker。
    /// dry_run=true 只做扫描+预检，不切换。
    ReloadResult Reload(bool dry_run, const std::vector<uint32_t>& only_workers);

    /// 切回上一次成功版本的快照。
    ReloadResult Rollback(const std::vector<uint32_t>& only_workers);

    Status      GetStatus() const;
    std::string WorkerVersion(uint32_t worker) const;

private:
    LuaReloadManager() = default;
    ~LuaReloadManager() = default;
    LuaReloadManager(const LuaReloadManager&)            = delete;
    LuaReloadManager& operator=(const LuaReloadManager&) = delete;

    ReloadResult ApplySnapshot(const SnapshotPtr& snap, bool dry_run,
                               const std::vector<uint32_t>& only_workers,
                               const std::string& action = "reload");
    SnapshotPtr  EnsureInitialSnapshot(std::string& err);

    struct State;
    static State& GetState();
};

} // namespace gb::lua_reload

namespace gb
{
/// Lua 绑定注册表（由 gb_assembly 注入；未注入时跳过绑定注册）
using LuaBindingsRegistrar = void (*)(std::shared_ptr<Script>&);
void SetLuaBindingsRegistrar(LuaBindingsRegistrar fn);
LuaBindingsRegistrar GetLuaBindingsRegistrar();
/// Worker 过载恢复回调（由 gb_assembly 注入，用于恢复背压暂停的连接）
using WorkerRecoveredHook = std::function<void()>;
void SetWorkerRecoveredHook(WorkerRecoveredHook hook);
} // namespace gb

} // export
