// ============================================================================
// gb.runtime.worker : core — Worker / WorkerManager / WorkerExecutor
//   IWorkerLogic / ServiceWorkerType / Worker / WorkerManager /
//   GbAsyncExecutor / WorkerExecutor / Lua 绑定与恢复钩子注册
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

export module gb.runtime.worker : core;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.timer;
import gb.script.core;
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
/// Lua 绑定注册表（由 gb_assembly 注入；未注入时跳过绑定注册）
using LuaBindingsRegistrar = void (*)(std::shared_ptr<Script>&);
void SetLuaBindingsRegistrar(LuaBindingsRegistrar fn);
LuaBindingsRegistrar GetLuaBindingsRegistrar();
/// Worker 过载恢复回调（由 gb_assembly 注入，用于恢复背压暂停的连接）
using WorkerRecoveredHook = std::function<void()>;
void SetWorkerRecoveredHook(WorkerRecoveredHook hook);
} // namespace gb
} // export
