module;
#include <exception>
#include <source_location>
#include <thread>
#include <cstdio>

#include <chrono>
#include <memory>
#include <functional>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <string>
module gb.runtime.app;
import gb.base.ctrl;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.contracts;
import gb.net.io;
import gb.runtime.admin;
import gb.runtime.network;
import gb.runtime.worker;
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#endif

// ---------------------------------------------------------------------------
// MainWorkerLogic — 主线程管理逻辑适配器
//
// 把 App 的生命周期虚函数（OnUpdate/OnTick）挂到 main_worker 的 IWorkerLogic 上，
// 使主线程与其他 Worker 走完全相同的驱动路径：
//   Worker::ProcessFrame → timer 更新 → 系统消息排干 → worker_logic_->OnUpdate → OnTick(accumulator)
//
// 返回非 0（原 App::Run 的 break 语义）→ 调用 App::Stop() 退出主循环
// ---------------------------------------------------------------------------
class App::MainWorkerLogic : public gb::IWorkerLogic
{
public:
    explicit MainWorkerLogic()
    {
    }

	int OnStartup() override {return 0;};
	int OnUpdate(float elapsed)  override {return 0;};
	int OnTick(float elapsed) override {return 0;};
	int OnCleanup() override {return 0;};
};


App::App(int argc, char* argv[])  : runding_(false), frame_duration_(std::chrono::milliseconds(33))
{
}

App::~App()
{
    log.UnInit();
}

void App::SetFrameRate(int fps)
{
    if (fps > 0)
    {
        frame_duration_ = std::chrono::milliseconds(1000 / fps);
    }
}


GbLogOptions App::BuildLogOptions()
{
    GbLogOptions opts;
    // 非服务进程（如单测主入口）也遵循统一规则：logs/test/test1_<启动时间戳>.log
    opts.file_path = gb::logcfg::BuildLogFilePath("logs", "test", 1, gb::logcfg::MakeLogStamp());
    opts.level     = "info";
    opts.console   = true;
    opts.async     = true;
    return opts;
}

int App::Init()
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    GbLogOptions log_opts = BuildLogOptions();
    if (!log.Init(log_opts))
    {
        fprintf(stderr, "Log initialization failed: file=%s level=%s\n",
                log_opts.file_path.c_str(), log_opts.level.c_str());
        return -1;
    }

    gb::WorkerManager::Instance()->InitMainWorker();

    // 主线程管理逻辑挂到 main_worker：App::OnUpdate/OnTick 由 Worker::ProcessFrame 统一驱动
    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (main_worker)
        main_worker->SetWorkerLogic(std::make_shared<App::MainWorkerLogic>());

    shutdown_manager_ = std::make_shared<gb::ShutdownManager>();
    shutdown_manager_->Initialize(
        [this](gb::ShutdownManager::ShutdownPhase phase) { OnPhaseStoppingIO(phase); },
        [this](gb::ShutdownManager::ShutdownPhase phase) { OnPhaseProcessingTasks(phase); },
        [this](gb::ShutdownManager::ShutdownPhase phase) { OnPhaseCompletingTimers(phase); },
        [this](gb::ShutdownManager::ShutdownPhase phase) { OnPhaseCleanup(phase); }
    );

    signal_handler_ = std::make_unique<gb::SignalHandler>();
    // 初始化失败（或 OnInit 失败）时的统一回滚：逆序停止信号处理器、线程池与 worker 线程，
    // 避免 main 直接 return 后进程退出时仍有后台线程访问已析构的静态对象。
    auto rollback_init = [this]() {
        if (signal_handler_)
        {
            signal_handler_->Cleanup();
            signal_handler_.reset();
        }
        gb::ThreadPoolScheduler::Instance()->Stop();
        gb::WorkerManager::Instance()->StopAndJoinWorkers();
    };

    // 信号处理函数只允许置原子标志/唤醒主线程，禁止在信号上下文里做清理或加锁；
    // 主循环检测到标志后退出，再由主线程按阶段完成优雅关闭。
    if (!signal_handler_->Initialize([this](gb::SignalHandler::SignalType) {
        Stop();
    }))
    {
        rollback_init();
        return -1;
    }
    // 抢占式线程池不在 App 层无条件启动：ServerApp 读完 config.yml 的
    // thread_pool.<服务名> 后按配置 Init（未配置/0 = 不启动），见 ServerApp::OnInit。
    if (OnInit() != 0)
    {
        rollback_init();
        return -1;
    }
    runding_ = true;
    return 0;
}

void App::Stop()
{
    runding_ = false;
    // 立即唤醒睡眠中的主线程帧循环，加速退出（否则最多等满一帧时长）
    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (main_worker)
        main_worker->WakeUp();
}

void App::OnPhaseStoppingIO(gb::ShutdownManager::ShutdownPhase phase)
{
    gb::log::Info(std::source_location::current(), "=== Phase 1: Stopping network IO ===");
    try
    {
        OnStopNetwork();
    }
    catch (const std::exception& e)
    {
        gb::log::Error(std::source_location::current(), "OnStopNetwork exception: {}", e.what());
    }
    if (io_service_pool_)
        io_service_pool_->GracefulStop();
    gb::log::Info(std::source_location::current(), "Network IO stopped, proceeding to next phase");
    if (shutdown_manager_)
        shutdown_manager_->NextPhase();
}

void App::OnPhaseCompletingTimers(gb::ShutdownManager::ShutdownPhase phase)
{
    gb::log::Info(std::source_location::current(), "=== Phase 2: Stopping workers ===");

    // 先 Drain 线程池：重度任务结束时把回投/回调 Post 到仍处于运行态的 Worker 队列；
    // 必须在 EnterShutdownMode（拒绝新 Post）/ StopAndJoinWorkers 之前完成，
    // 否则池任务结束时回投会被 shutting_down_ 拒绝而丢回调。
    auto* tp = gb::ThreadPoolScheduler::Instance();
    if (tp->Running())
    {
        gb::log::Info(std::source_location::current(), "Draining ThreadPool (threads: {}, pending: {})", tp->ThreadCount(), tp->PendingCount());
        tp->Stop();
        gb::log::Info(std::source_location::current(), "ThreadPool drained");
    }

    // 阻止新任务进入 worker；普通 worker 线程会排干队列、在自身线程执行 OnCleanup 后退出
    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (main_worker)
        main_worker->EnterShutdownMode();
    for (auto& worker : gb::WorkerManager::Instance()->GetWorkers())
    {
        if (worker)
            worker->EnterShutdownMode();
    }

    // 停止并 join 所有普通 worker（必须在本线程之外完成 join，避免主线程直接操作 worker 状态）
    gb::WorkerManager::Instance()->StopAndJoinWorkers();

    gb::log::Info(std::source_location::current(), "All worker threads stopped");
    if (shutdown_manager_)
        shutdown_manager_->NextPhase();
}

void App::OnPhaseProcessingTasks(gb::ShutdownManager::ShutdownPhase phase)
{
    gb::log::Info(std::source_location::current(), "=== Phase 3: Processing pending tasks ===");

    // 线程池已在阶段 2 关闭前 Drain（此时 Running() 为 false，这里仅作兜底幂等调用）
    auto* tp = gb::ThreadPoolScheduler::Instance();
    if (tp->Running())
    {
        gb::log::Info(std::source_location::current(), "Draining ThreadPool (threads: {}, pending: {})", tp->ThreadCount(), tp->PendingCount());
        tp->Stop();
        gb::log::Info(std::source_location::current(), "ThreadPool drained");
    }

    // 普通 worker 已在阶段 2 于各自线程中排干任务；此处仅主 worker 由主线程安全排干
    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (main_worker)
    {
        std::function<void()> task;
        while (main_worker->TryDequeueEvent(task))
        {
            if (task)
                task();
        }
    }

    if (shutdown_manager_)
        shutdown_manager_->NextPhase();
}

void App::OnPhaseCleanup(gb::ShutdownManager::ShutdownPhase phase)
{
    gb::log::Info(std::source_location::current(), "=== Phase 4: Cleaning up resources ===");

    if (cleanup_done_)
    {
        gb::log::Warn(std::source_location::current(), "Cleanup already executed, skip duplicate call");
    }
    else
    {
        cleanup_done_ = true;
        if (0 != OnCleanup())
            gb::log::Error(std::source_location::current(), "OnCleanup failed");
    }

    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (main_worker)
        main_worker->OnCleanup();

    OnUnInit();

    if (signal_handler_)
        signal_handler_->Cleanup();

    gb::ThreadPoolScheduler::Instance()->Stop();

    gb::log::Info(std::source_location::current(), "All resources cleaned up, shutdown complete");

    if (shutdown_manager_)
        shutdown_manager_->NextPhase();
}

void App::Run()
{
    auto main_worker = gb::WorkerManager::Instance()->GetMainWorker();
    if (!main_worker)
        return;

    if (0 != OnStartup())
    {
        return;
    }

    gb::NetworkManager::Instance()->Freeze();

    auto last_time = std::chrono::steady_clock::now();
    while (runding_)
    {
        if (gb::SignalHandler::IsSignalReceived())
            break;
        auto                         current_time = std::chrono::steady_clock::now();
        std::chrono::duration<float> elapsed      = current_time - last_time;
        last_time                                 = current_time;

        // ── 1. 冻结实体路由表 ──
        gb::NetworkManager::Instance()->GetRouter().FreezeEntityRoutes();

        // ── 2. 主线程 Worker 帧循环（唯一逻辑入口）──
        //    内部顺序：TimerManager 更新 → 系统消息排干 → OnUpdate(真实 delta)
        //             → OnTick(accumulator 恒定节拍，由 MainWorkerLogic 转发到 App::OnUpdate/OnTick)
        if (main_worker)
            main_worker->ProcessFrame(elapsed.count());

        // ── 3. 帧率控制：等待剩余帧时间；系统消息入队时 notify 立即唤醒 ──
        auto frame_end_time = std::chrono::steady_clock::now();
        auto frame_time     = frame_end_time - current_time;
        if (frame_time < frame_duration_)
            main_worker->WaitForFrame(
                std::chrono::duration_cast<std::chrono::milliseconds>(frame_duration_ - frame_time));
    }

    gb::log::Info(std::source_location::current(), "Main loop exited, starting graceful shutdown");

    if (shutdown_manager_)
    {
        if (!shutdown_manager_->IsShuttingDown())
            shutdown_manager_->Shutdown();
        shutdown_manager_->WaitForShutdown();
    }
}
