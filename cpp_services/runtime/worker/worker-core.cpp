module;
#include <exception>
#include <source_location>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <filesystem>

#include <string>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <functional>
#include <map>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <future>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/coro/Lazy.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <vector>
#include <concurrentqueue.h>
#include <condition_variable>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <limits>
#include <async_simple/Executor.h>
#include <coroutine>
#include <optional>
#include <type_traits>
module gb.runtime.worker;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.timer;
import gb.script.core;
// OnTick(elapsed) 语义选择：固定步长（默认）。原 define/def.h 的 TICK_FIXED_STEP / TICK_REAL_INTERVAL
// 宏不可跨模块导出，改为本实现单元内的本地开关；定义 TICK_REAL_INTERVAL 则改用真实间隔。
#ifndef TICK_REAL_INTERVAL
#define TICK_FIXED_STEP
#endif

namespace gb
{

namespace
{
std::atomic<LuaBindingsRegistrar> g_lua_bindings_registrar{nullptr};

void ReportWorkerTaskError(const char* where, const std::exception* error = nullptr) noexcept
{
    try
    {
        if (error)
            gb::log::Error(std::source_location::current(), "worker task exception in {}: {}", where, error->what());
        else
            gb::log::Error(std::source_location::current(), "worker task unknown exception in {}", where);
    }
    catch (...) {} // 日志故障不得将正常的关闭流程改道为 std::terminate。
}

template<typename Task>
bool RunWorkerTask(Task& task, const char* where) noexcept
{
    try
    {
        task();
        return true;
    }
    catch (const std::exception& e)
    {
        ReportWorkerTaskError(where, &e);
    }
    catch (...)
    {
        ReportWorkerTaskError(where);
    }
    return false;
}
} // namespace

void SetLuaBindingsRegistrar(LuaBindingsRegistrar fn)
{
    g_lua_bindings_registrar.store(fn, std::memory_order_release);
}

LuaBindingsRegistrar GetLuaBindingsRegistrar()
{
    return g_lua_bindings_registrar.load(std::memory_order_acquire);
}

Worker::Worker(WorkerType type)
	: worker_type_(type)
{
	scriptPtr_ = std::make_shared<Script>();
    timer_manager_ = std::make_unique<TimerManager>();
}

Worker::~Worker()
{
	Stop();
}


void Worker::Init(uint32_t id, size_t index)
{
    thread_id_ = id;
    index_     = index;
    index_label_ = std::to_string(index);
    metrics_ = std::make_unique<metrics::WorkerMetrics>(index_label_);
    executor_  = std::make_shared<WorkerExecutor>(weak_from_this(), false);
    async_executor_ = std::make_shared<GbAsyncExecutor>(executor_);
}

void Worker::SetWorkerLogic(std::shared_ptr<IWorkerLogic> worker_logic)
{
    worker_logic_ = worker_logic;
}

void Worker::OnStart()
{
    if (worker_type_ == WorkerType::MAIN)
        gb::log::Info(std::source_location::current(), "Main worker start");
    else
        gb::log::Info(std::source_location::current(), "Worker start index:{}", index_);
    runing_.store(true);
    InitLua();
}   


void Worker::Run()
{
    auto last_frame_time = std::chrono::steady_clock::now();
    last_tick_time_      = last_frame_time; // 重置 tick 间隔基准，避免首帧 delta 包含线程启动时间
    while (true)
    {
        if (!runing_.load())
        {
            // 优雅关闭：退出前处理完剩余任务
            std::function<void()> func;
            if (!events_.try_dequeue(func))
                break;
            if (func)
                RunWorkerTask(func, "shutdown drain");
            continue;
        }

        // 计算自上一帧以来的时间
        auto                        frame_start = std::chrono::steady_clock::now();
        std::chrono::duration<float> elapsed    = frame_start - last_frame_time;
        last_frame_time                        = frame_start;

        ProcessFrame(elapsed.count());

        // 帧率控制：等待剩余帧时间
        // cv notify_one（来自 EnqueueTask）提前唤醒以立即处理任务
        // 注意：不再依赖 size_approx() 判断，因为它在高并发时不准确
        // 提前唤醒后会在 ProcessFrame 中处理队列中的所有任务
        auto frame_time = std::chrono::steady_clock::now() - frame_start;
        auto remaining  = frame_duration_ - frame_time;
        if (remaining > std::chrono::milliseconds::zero())
        {
            std::unique_lock<std::mutex> lk(event_mutex_);
            // 谓词 wait：消费入队标志。enqueue 后必置标志（EnqueueTask 先
            // store 再 notify），因此谓词为 true ⇔ 队列有任务待处理（或已停止），
            // notify 丢失不再导致睡满一帧
            event_cv_.wait_for(lk, remaining, [this]() {
                return !runing_.load(std::memory_order_acquire) ||
                       event_pending_.exchange(false, std::memory_order_acquire);
            });
        }
    }

    // 退出循环前：在所属线程内完成必要清理（OnCleanup 幂等，只会执行一次）
    OnCleanup();
}

void Worker::ProcessFrame(float elapsed)
{
    if (shutting_down_.load())
        return;
    const auto frame_begin = std::chrono::steady_clock::now();
    OnUpdate(elapsed);

    // tick：恒定帧时长节拍（accumulator 按真实流逝时间触发，不受事件唤醒影响）
    tick_accum_ms_ += elapsed * 1000.0f;
    const float frame_ms = static_cast<float>(frame_duration_.count());
    int         ticks    = 0;
    while (tick_accum_ms_ >= frame_ms && ticks < kMaxTicksPerFrame)
    {
#ifdef TICK_FIXED_STEP
        // 固定步长：elapsed = 恒定帧时长（逻辑时钟，确定性/可回放/反作弊）
        OnTick(frame_ms / 1000.0f);
#else // TICK_REAL_INTERVAL
        // 真实间隔：elapsed = 距上次 tick 调用的真实时间差
        // （卡顿首 tick 传大 delta，同帧补的 tick 传 ≈0ms）
        auto                        tick_now    = std::chrono::steady_clock::now();
        std::chrono::duration<float> tick_delta = tick_now - last_tick_time_;
        last_tick_time_                           = tick_now;
        OnTick(tick_delta.count());
#endif
        tick_accum_ms_ -= frame_ms;
        ticks++;
    }
    if (ticks >= kMaxTicksPerFrame)
        tick_accum_ms_ = 0.0f; // spiral 保护：丢弃积压，防死亡螺旋

    // 指标采样封装在 WorkerMetrics（每帧队列/过载/RPC，1s 窗口 CPU/帧耗时）
    if (metrics_)
    {
        const double frame_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - frame_begin).count();
        metrics_->SampleFrame(events_.size_approx(),
                              overloaded_.load(std::memory_order_acquire),
                              pending_rpcs_.size(), frame_ms);
    }
}

void Worker::SetFrameRate(int fps)
{
    if (fps > 0)
        frame_duration_ = std::chrono::milliseconds(1000 / fps);
}

void Worker::Stop()
{
     runing_.store(false);
     event_cv_.notify_all();

}

void Worker::EnterShutdownMode()
{
    shutting_down_.store(true);
    gb::log::Info(std::source_location::current(), "Worker {} entering shutdown mode", index_);
}

bool Worker::CleanupInWorkerThread(int timeout_ms)
{
    if (worker_type_ == WorkerType::MAIN || !runing_.load())
    {
        OnCleanup();
        return true;
    }

    if (cleanup_done_.load())
    {
        return true;
    }

    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    if (!EnqueueTask([self = shared_from_this(), done]() {
            struct Complete
            {
                std::shared_ptr<std::promise<void>> promise;
                ~Complete() { promise->set_value(); } // 即使 OnCleanup 抛异常也解除等待。
            } complete{std::move(done)};
            self->OnCleanup();
        }, true))
    {
        return false;
    }

    if (timeout_ms < 0)
    {
        future.wait();
        return true;
    }

    return future.wait_for(std::chrono::milliseconds(timeout_ms)) == std::future_status::ready;
}

int Worker::OnStartup()
{

    if (worker_logic_)
		worker_logic_->OnStartup();
    return 0;
}

int Worker::OnUpdate(float elapsed)
{

    std::function<void()> func;
    while (events_.try_dequeue(func))
    {
        if (func)
            RunWorkerTask(func, "OnUpdate");
        if (metrics_)
            metrics_->OnTaskExecuted();
    }

    // 背压恢复：过载后排干到低水位以下，标记健康并通知恢复回调
    // （滞回区间 [low, high) 内保持过载状态，防止频繁抖动）
    if (overloaded_.load(std::memory_order_acquire) &&
        events_.size_approx() < low_watermark_)
    {
        overloaded_.store(false, std::memory_order_release);
        if (recovered_callback_)
            RunWorkerTask(recovered_callback_, "recovery");
    }

    if (worker_logic_)
        worker_logic_->OnUpdate(elapsed);
    return 0;
}

int Worker::OnTick(float elapsed)
{
    if (timer_manager_)
        timer_manager_->Update();

    if (worker_logic_)
		worker_logic_->OnTick(elapsed);
    return 0;
}

int Worker::OnCleanup()
{
    // 保证只清理一次（普通 worker 由 Run 退出时调用，主 worker 由 App 关闭阶段调用）
    if (cleanup_done_.exchange(true))
        return 0;
    shutting_down_.store(true);
    if (timer_manager_)
        timer_manager_->EnterShutdownMode();
    if (worker_logic_)
    {
        try
        {
            worker_logic_->OnCleanup();
        }
        catch (...)
        {
            ReportWorkerTaskError("OnCleanup");
        }
    }
    pending_rpcs_.clear();
    Stop();
    // 关闭时丢弃尚未执行的任务：真正排空队列以释放回调捕获的脚本/会话资源；
    // 不执行这些任务（阶段 2/3 在此之前已完成必要排干）。
    {
        std::function<void()> discarded;
        while (events_.try_dequeue(discarded))
            discarded = nullptr;
    }
	return 0;
}

bool Worker::Post(const std::function<void(void)>& handler)
{
    std::function<void(void)> task = handler;
    return EnqueueTask(std::move(task), false);
}

bool Worker::Post(std::function<void(void)>&& handler)
{
    return EnqueueTask(std::move(handler), false);
}

bool Worker::InvokeSync(std::function<void()> fn)
{
    if (!fn)
        return false;
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur.get() == this)
    {
        fn();
        return true;
    }
    auto done = std::make_shared<std::promise<void>>();
    auto fut  = done->get_future();
    if (!Post([fn = std::move(fn), done]() mutable {
            struct Complete
            {
                std::shared_ptr<std::promise<void>> promise;
                ~Complete() { promise->set_value(); }
            } complete{std::move(done)};
            fn();
        }))
    {
        return false;
    }
    fut.wait();
    return true;
}

uint32_t Worker::GetWorkerId()
{
	return thread_id_;
}


uint32_t Worker::GetIndex()
{
    return index_;
}

uint32_t Worker::AllocRpcSeq()
{
    return rpc_seq_counter_.fetch_add(1, std::memory_order_relaxed);
}

void Worker::StorePendingRpc(uint32_t local_seq, std::shared_ptr<void> call)
{
    pending_rpcs_[local_seq] = std::move(call);
}

std::shared_ptr<void> Worker::TakePendingRpc(uint32_t local_seq)
{
    auto it = pending_rpcs_.find(local_seq);
    if (it == pending_rpcs_.end())
        return nullptr;
    auto call = std::move(it->second);
    pending_rpcs_.erase(it);
    return call;
}

std::unique_ptr<TimerManager>& Worker::GetTimerManager()
{
    return timer_manager_;
}

std::shared_ptr<WorkerExecutor> Worker::GetExecutor() const
{
    return executor_;
}

async_simple::Executor* Worker::getAsyncSimpleExecutor() const
{
    return async_executor_.get();
}

std::string Worker::ResolveEntry() const
{
    return gb::lua_reload::ResolveWorkerEntry(gb::lua_reload::GetConfig(), IsMainWorker());
}

void Worker::InitLua()
{
    const auto  cfg   = gb::lua_reload::GetConfig();
    std::string root  = cfg.script_root;
    for (char& c : root)
    {
        if (c == '\\')
            c = '/';
    }
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    const std::string entry = ResolveEntry();

    std::string main_content;
    std::ifstream in(root + "/" + entry, std::ios::binary);
    if (in)
    {
        std::ostringstream ss;
        ss << in.rdbuf();
        main_content = ss.str();
    }
    else
    {
        gb::log::Warn(std::source_location::current(), "[Lua] entry script not found: {}/{}", root, entry);
    }

    std::string err;
    if (!SetupScript(scriptPtr_, main_content, err))
        gb::log::Error(std::source_location::current(), "[Lua] init failed root={} entry={}: {}", root, entry, err);
    else
        gb::log::Info(std::source_location::current(), "[Lua] initialized worker={} root={} entry={} mode={}", index_, root, entry,
                 cfg.debug ? "debug" : "sandbox");
}

bool Worker::SetupScript(const std::shared_ptr<Script>& target, const std::string& main_content, std::string& err)
{
    const auto  cfg     = gb::lua_reload::GetConfig();
    const bool  legacy  = cfg.debug || gb::lua_sandbox::TestCompat();
    std::string root    = cfg.script_root;
    for (char& c : root)
    {
        if (c == '\\')
            c = '/';
    }
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    const std::string entry = ResolveEntry();

    std::shared_ptr<Script> sp = target;

    // 1. 标准库：生产收紧（沙箱），开发/测试保持旧行为（全量库）
    gb::lua_sandbox::OpenLibraries(*sp, cfg.debug);
    if (!legacy)
    {
        if (!gb::lua_sandbox::ConfigureRequire(*sp, root, err))
            return false;
    }

    // 2. C++ 绑定（由 gb_assembly 注入的 RegisterLuaBindings 统一注册）
    if (auto registrar = GetLuaBindingsRegistrar())
        registrar(sp);

    // 3. 开发/测试模式：保留 LuaPanda 调试器与 socket.core 加载
    if (legacy)
    {
        std::string lua_socket = gb::kMyDebugMode
            ? ResPath::Instance()->GetCurrentExeDirectory()
            : ResPath::Instance()->FindResPath("../Release/bin/");
#ifndef _WIN32
        lua_socket += "?.so";
#else
        lua_socket += "?.dll";
#endif
        try
        {
            sol::function require = (*sp)["require"];
            if (require.valid())
            {
                std::string package_cpath = (*sp)["package"]["cpath"].get<std::string>();
                (*sp)["package"]["cpath"] = package_cpath + ";" + lua_socket;
                require("socket.core");
            }
        }
        catch (const std::exception& e)
        {
            gb::log::Warn(std::source_location::current(), "[Lua] require(\"socket.core\") skipped: {}", e.what());
        }

        std::string package_path = (*sp)["package"]["path"].get<std::string>();
        (*sp)["package"]["path"] = package_path + ";" + root + "/?.lua";
        sp->safe_script_file(root + "/debug/start_debug.lua", [](lua_State*, sol::protected_function_result pfr) {
            if (!pfr.valid())
            {
                sol::error e = pfr;
                gb::log::Error(std::source_location::current(), "Start Lua Debug Fail {}", e.what());
            }
            return pfr;
        });
    }

    // 4. 执行入口脚本（相对 root，默认 server/<service>/main.lua）
    return sp->LoadFromMemory(root + "/" + entry, main_content, err);
}

bool Worker::RunLuaHook(Script& script, const char* hook_name, std::string* err)
{
    sol::object fn_obj = script[hook_name];
    if (!fn_obj.valid() || fn_obj.get_type() == sol::type::nil)
        return true;
    if (fn_obj.get_type() != sol::type::function)
        return true;

    sol::protected_function fn = fn_obj.as<sol::protected_function>();
    sol::protected_function_result result = fn();
    if (!result.valid())
    {
        sol::error e = result;
        if (err)
            *err = e.what();
        gb::log::Error(std::source_location::current(), "[LuaReload] hook {} failed: {}", hook_name, e.what());
        return false;
    }
    return true;
}

bool Worker::ReloadLua(const std::string& fingerprint, const std::map<std::string, std::string>& files, std::string& err)
{
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur.get() != this)
    {
        err = "ReloadLua must be called on the owning worker thread";
        return false;
    }
    const std::string entry = ResolveEntry();
    auto it = files.find(entry);
    if (it == files.end())
    {
        err = entry + " missing from script snapshot";
        return false;
    }
    const std::string version = "src#" + fingerprint.substr(0, 8);

    auto old = scriptPtr_;
    if (old)
    {
        std::string hook_err;
        if (!RunLuaHook(*old, "OnHotLeave", &hook_err))
            gb::log::Warn(std::source_location::current(), "[LuaReload] worker={} OnHotLeave error: {}", index_, hook_err);
    }

    auto fresh = std::make_shared<Script>();
    const uint64_t prev_gen = lua_generation_;
    const uint64_t new_gen  = prev_gen + 1;
    lua_generation_ = new_gen;

    std::string setup_err;
    if (!SetupScript(fresh, it->second, setup_err))
    {
        if (timer_manager_)
            timer_manager_->UnRegisterTimersByOwner(new_gen);
        lua_generation_ = prev_gen;
        err = entry + " load failed: " + setup_err;
        // 新状态中可能已有部分注册（网络/HTTP 回调/异步在途），保留而不是立即销毁避免悬空
        retired_scripts_.push_back({fresh, std::chrono::steady_clock::now()});
        if (retired_scripts_.size() > kMaxRetiredScripts)
            retired_scripts_.erase(retired_scripts_.begin());
        return false;
    }

    // OnHotEnter 在新状态执行；钩子报错不回滚（main.lua 的注册已生效），仅记录
    std::string hook_err;
    if (!RunLuaHook(*fresh, "OnHotEnter", &hook_err))
        gb::log::Warn(std::source_location::current(), "[LuaReload] worker={} OnHotEnter error: {}", index_, hook_err);

    // 取消旧脚本代创建的定时器（C++ 侧 owner=0 定时器不受影响）
    size_t cancelled = 0;
    if (timer_manager_)
        cancelled = timer_manager_->UnRegisterTimersByOwner(prev_gen);

    scriptPtr_ = fresh;
    if (old)
    {
        retired_scripts_.push_back({old, std::chrono::steady_clock::now()});
        if (retired_scripts_.size() > kMaxRetiredScripts)
            retired_scripts_.erase(retired_scripts_.begin());
    }

    gb::log::Info(std::source_location::current(), "[LuaReload] worker={} switched to {} (cancelled_old_timers={} retired={})",
             index_, version, cancelled, retired_scripts_.size());
    return true;
}

bool Worker::EnqueueTask(std::function<void(void)>&& handler, bool force)
{
    if (!handler)
        return false;

    if (!force && shutting_down_.load())
        return false;

    if (!runing_.load())
        return false;
    if (!force && shutting_down_.load())
        return false;

    // 背压 L4（硬上限兜底）：队列超过绝对上限，拒绝入队防止内存爆炸
    // 正常过载拦截在投递端（WorkerExecutor::Dispatch 检查 IsOverloaded），
    // 此处是最后防线，返回 false 由调用方决定丢弃或重试
    if (events_.size_approx() >= kHardQueueLimit)
        return false;

    events_.enqueue(std::move(handler));
    // 在 event_mutex_ 内置位，再 notify：与帧循环 wait 的谓词检查互斥，
    // 消除“谓词检查为 false → 尚未进入 wait”窗口内的通知丢失。
    {
        std::lock_guard<std::mutex> lock(event_mutex_);
        event_pending_.store(true, std::memory_order_release);
    }
    event_cv_.notify_one();

    // 背压 L1：入队后达到高水位，标记过载（投递端据此停投）
    if (events_.size_approx() >= high_watermark_)
        overloaded_.store(true, std::memory_order_release);

    return true;
}

void Worker::SetBackpressureThresholds(size_t high_watermark, size_t low_watermark)
{
    if (high_watermark > low_watermark)
    {
        high_watermark_ = high_watermark;
        low_watermark_  = low_watermark;
    }
}

bool Worker::WaitForFrame(std::chrono::milliseconds duration)
{
    std::unique_lock<std::mutex> lk(event_mutex_);
    // 谓词 wait（同 Run）：enqueue 后置标志，notify 丢失由谓词兜底；
    // 伪唤醒时谓词为 false 则继续等待，不误判"有事件"
    event_cv_.wait_for(lk, duration, [this]() {
        return !runing_.load(std::memory_order_acquire) ||
               event_pending_.exchange(false, std::memory_order_acquire);
    });
    return events_.size_approx() > 0;
}

void Worker::WakeUp()
{
    event_cv_.notify_all();
}

}
