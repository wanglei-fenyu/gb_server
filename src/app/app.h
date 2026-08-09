#pragma once
#include "types.h"
#include <memory>
#include <chrono>
#include <atomic>
#include <functional>
#include "ctrl/shutdown.h"
#include "ctrl/signal_handler.h"
#include "log/log.h"

namespace gb
{
class Worker;
class IoServicePool;
}

class App{
public:
    App(int argc, char* argv[]);
          virtual ~App();
	APP_TYPE GetAppType() { return appType_; }
    void SetFrameRate(int fps);
    int Init();
    void Stop();
    void Run();

protected:
	virtual int OnInit() = 0;
    virtual int OnStartup() = 0;
    /// 主线程管理帧（由 main_worker 的 MainWorkerLogic 在 Worker::ProcessFrame 内驱动：
    /// timer 更新 → 系统消息排干 → OnUpdate(真实 delta) → OnTick(accumulator 节拍)）
    virtual int OnUpdate(float) = 0;
    virtual int OnTick(float) = 0;
    virtual int OnCleanup() = 0;
    virtual int OnUnInit() = 0;

protected:
	APP_TYPE appType_;
private:
    /// 主线程管理逻辑适配器：把 App::OnUpdate/OnTick 挂到 main_worker 的 IWorkerLogic 上
    class MainWorkerLogic;
    std::atomic<bool> runding_;
    std::chrono::milliseconds frame_duration_;
    std::unique_ptr<gb::SignalHandler> signal_handler_;
    std::shared_ptr<gb::ShutdownManager> shutdown_manager_;
    std::shared_ptr<gb::IoServicePool> io_service_pool_;
    GbLog                log;

private:
    // 关闭阶段处理器
    void OnPhaseStoppingIO(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseProcessingTasks(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseCompletingTimers(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseCleanup(gb::ShutdownManager::ShutdownPhase phase);
};
