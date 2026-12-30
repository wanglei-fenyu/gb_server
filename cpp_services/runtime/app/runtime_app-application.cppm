// ============================================================================
// gb.runtime.app : application — App 主循环与优雅关闭阶段
// ============================================================================
module;
#include <memory>
#include <chrono>
#include <atomic>

export module gb.runtime.app : application;
import gb.base.ctrl;
import gb.base.log;
import gb.contracts;
import gb.net.io;
import gb.runtime.admin;
import gb.runtime.network;
import gb.runtime.worker;
export {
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
    virtual int OnCleanup() = 0;
    virtual int OnUnInit() = 0;

    /// 子类可覆盖以定制日志配置（App::Init 初始化日志前调用）。
    /// 默认：logs/test/test1_<时间戳>.log，info，控制台+文件，异步。
    virtual GbLogOptions BuildLogOptions();

    /// 关闭第 1 阶段：停止网络（关闭监听、断开连接、停止网络 IO 线程）。
    /// 基类默认空实现；ServerApp 覆写为停止 gb::Server。
    virtual void OnStopNetwork() {}

protected:
	APP_TYPE appType_{APP_None};
private:
    /// 主线程管理逻辑适配器：把 App::OnUpdate/OnTick 挂到 main_worker 的 IWorkerLogic 上
    class MainWorkerLogic;
    std::atomic<bool> runding_;
    std::chrono::milliseconds frame_duration_;
    std::unique_ptr<gb::SignalHandler> signal_handler_;
    std::shared_ptr<gb::ShutdownManager> shutdown_manager_;
    std::shared_ptr<gb::IoServicePool> io_service_pool_;
    bool                               cleanup_done_ = false;
    GbLog                log;

private:
    // 关闭阶段处理器
    void OnPhaseStoppingIO(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseProcessingTasks(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseCompletingTimers(gb::ShutdownManager::ShutdownPhase phase);
    void OnPhaseCleanup(gb::ShutdownManager::ShutdownPhase phase);
};
} // export
