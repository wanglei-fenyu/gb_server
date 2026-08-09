#include "worker.h"
#include "log/log.h"
#include "script/register_script.h"
#include "misc/res_path.h"
#include "network/rpc/executor.h"
#include "network/rpc/rpc_call.h"

namespace gb
{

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
        LOG_INFO("Main worker start");
    else
        LOG_INFO("Worker start index:{}", index_);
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
                func();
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
}

void Worker::ProcessFrame(float elapsed)
{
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
    LOG_INFO("Worker {} entering shutdown mode", index_);
}

bool Worker::CleanupInWorkerThread(int timeout_ms)
{
    if (worker_type_ == WorkerType::MAIN)
    {
        OnCleanup();
        return true;
    }

    if (!runing_.load())
    {
        return true;
    }

    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    if (!EnqueueTask([self = shared_from_this(), done]() {
            self->OnCleanup();
            done->set_value();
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
            func();
    }

    // 背压恢复：过载后排干到低水位以下，标记健康并通知恢复回调
    // （滞回区间 [low, high) 内保持过载状态，防止频繁抖动）
    if (overloaded_.load(std::memory_order_acquire) &&
        events_.size_approx() < low_watermark_)
    {
        overloaded_.store(false, std::memory_order_release);
        if (recovered_callback_)
            recovered_callback_();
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
    if (worker_logic_)
		worker_logic_->OnCleanup();
    Stop();
	return 0;
}

void Worker::Post(const std::function<void(void)>& handler)
{
    std::function<void(void)> task = handler;
    EnqueueTask(std::move(task), false);
}

void Worker::Post(std::function<void(void)>&& handler)
{
    EnqueueTask(std::move(handler), false);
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

void Worker::StorePendingRpc(uint32_t local_seq, RpcCallPtr call)
{
    pending_rpcs_[local_seq] = std::move(call);
}

RpcCallPtr Worker::TakePendingRpc(uint32_t local_seq)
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

void Worker::InitLua()
{
	using sol::lib;
	if (!scriptPtr_)
		return;
	scriptPtr_->open_libraries(lib::base, lib::package, lib::string, lib::table, lib::os, lib::bit32, lib::coroutine, lib::count, lib::debug, lib::ffi, lib::io, lib::jit, lib::math, lib::utf8);
	_lua_(scriptPtr_);
	sol::function require = (*scriptPtr_)["require"];
#ifdef MY_DEBUG_MODE
	std::string _lua_socket = ResPath::Instance()->GetCurrentExeDirectory();
#else
	std::string _lua_socket = ResPath::Instance()->FindResPath("../Release/bin/");
#endif

#if ENGINE_PLATFORM != PLATFORM_WIN32
	_lua_socket += "?.so";
#else
	_lua_socket += "?.dll";
#endif
	std::string package_cpath = (*scriptPtr_)["package"]["cpath"].get<std::string>();
	(*scriptPtr_)["package"]["cpath"] = package_cpath + ";" + _lua_socket;
	require("socket.core");

	std::string script_path = ResPath::Instance()->FindResPath("../script");
	std::string package_path = (*scriptPtr_)["package"]["path"];
	package_path += ";" + script_path + "/?.lua";
	(*scriptPtr_)["package"]["path"] = package_path;
	scriptPtr_->safe_script_file(script_path + "/start_debug.lua", [](lua_State*, sol::protected_function_result pfr) {
		if (!pfr.valid())
		{
			sol::error err = pfr;
			LOG_ERROR("Start Lua Debug Fail {}", err.what());
		}
		return pfr;
	});

	std::string scriptRootPath = ResPath::Instance()->FindResPath("../script/main.lua");
	scriptPtr_->Load(scriptRootPath);
}

bool Worker::EnqueueTask(std::function<void(void)>&& handler, bool force)
{
    if (!handler)
        return false;

    if (!force && shutting_down_.load())
        return false;

    if (!runing_.load())
        return false;

    // 背压 L4（硬上限兜底）：队列超过绝对上限，拒绝入队防止内存爆炸
    // 正常过载拦截在投递端（WorkerExecutor::Dispatch 检查 IsOverloaded），
    // 此处是最后防线，返回 false 由调用方决定丢弃或重试
    if (events_.size_approx() >= kHardQueueLimit)
        return false;

    events_.enqueue(std::move(handler));
    // 先置入队标志（release），再 notify：谓词 wait 消费标志，
    // 即使 notify_one 丢失（目标 worker 未在等待），帧循环下一轮 wait 前
    // 也会因谓词为 true 而不睡觉，直接处理队列
    event_pending_.store(true, std::memory_order_release);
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
