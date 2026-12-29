// ============================================================================
// gb.runtime.app — 头文件合并模块（S7）
// 源：common/app/app.h, common/app/server_assembly.h, common/app/server_app.h
// ============================================================================
module;
#include <memory>
#include <chrono>
#include <atomic>
#include <functional>
#include <string>

export module gb.runtime.app;
export import gb.base.ctrl;
export import gb.base.log;
export import gb.contracts;
export import gb.net.io;
export import gb.runtime.admin;
export import gb.runtime.network;
export import gb.runtime.worker;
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

class ServerApp;

namespace gb
{

/// ServerApp 与上层装配之间的接口。
///
/// gb_runtime 只调用这里的方法，不直接 include 任何 middleware：
///   - OnPreInit：OnInit 早期、Worker 创建前的 fail-fast 初始化（如 MongoDB）
///   - OnServicesReady：OnInit 末尾、网络与 admin 就绪后的尽力连接/注册（NATS/etcd）
///   - OnWorkersStarted：OnStartup 所有 Worker 启动完成后的激活（NATS 分片订阅）
///   - OnStopEndpoints：停止阶段先关闭中间件在共享 IO 池上的常驻操作
///   - OnRelease：释放运行期资源（etcd 注销、NATS 断开等）
///
/// 具体实现由 gb_assembly 提供（DefaultServerAssembly），服务 App 显式注入。
class ServerAssembly
{
public:
    virtual ~ServerAssembly() = default;

    virtual bool OnPreInit(ServerApp& app, std::string& err)
    {
        (void)app;
        (void)err;
        return true;
    }
    virtual void OnServicesReady(ServerApp& app) { (void)app; }
    virtual void OnWorkersStarted(ServerApp& app) { (void)app; }
    virtual void OnStopEndpoints(ServerApp& app) { (void)app; }
    virtual void OnRelease(ServerApp& app) { (void)app; }

    /// etcd 服务注册器（实际类型 gb::ServiceRegistry，由 gb.middleware.etcd 模块定义）；
    /// 未装配时返回 nullptr。用 void* 避免 runtime 接口依赖中间件模块类型
    /// （模块导出类型不能与全局模块前置声明共存）。
    virtual void* Registry() { return nullptr; }
};

} // namespace gb

/// 默认工作线程逻辑——子类可以覆盖或替换
struct DefaultWorkerLogic : public gb::IWorkerLogic
{
    virtual int OnStartup() override;
    virtual int OnUpdate(float elapsed) override;
    virtual int OnTick(float elapsed) override;
    virtual int OnCleanup() override;
};

/// 所有游戏服务器进程（登录、网关、场景）的基类。
///
/// 封装了通用的启动流程：
///   - CLI 参数解析 (-t <APP_TYPE> -r <res_path>)
///   - Worker 创建 + Router 注册
///   - TCP 服务器启动（根据 APP_TYPE 从 server_config.xml 中查找 ip:port）
///   - NetworkManager 初始化
///   - 优雅生命周期钩子
class ServerApp : public App
{
public:
    /// @param argc,argv  来自 main()。期望 -t <type_value> -r <res_path> [-i 实例] [-g 组号] [-w 权重]
    ServerApp(int argc, char* argv[]);
    virtual ~ServerApp() = default;

    /// 注入上层装配（中间件连接/注册等）；服务 App 构造函数里显式调用。
    /// 未注入时所有装配钩子为空实现（测试/无中间件场景）。
    void SetAssembly(std::unique_ptr<gb::ServerAssembly> assembly);

protected:
    // App 生命周期覆写
    virtual int OnInit() override;
    virtual int OnStartup() override;
    virtual void OnStopNetwork() override;
    virtual int OnCleanup() override;
    virtual int OnUnInit() override;
    /// 读取 config.yml 的 log: 段，按 logs/<service>/<service><实例号>_<时间戳>.log 落盘
    virtual GbLogOptions BuildLogOptions() override;

    /// TCP 已接受连接关闭回调（在连接所属 IO 线程调用；子类若需感知客户端断线，
    /// 必须自行保证线程安全，通常只做索引查询后 Post 到对应逻辑 Worker）。
    virtual void OnSessionClosed(const gb::SessionPtr& /*session*/) {}

    /// 子类可重写以注册自定义的 Listen/Register 处理器。
    /// 在 OnInit() 中，Worker 创建之后、Server::Start() 之后调用
    /// （此时 server_->GetIoServicePool() 已可用，可共享 IO 池的 io_context）。
    virtual int OnServerInit() { return 0; }

    /// 子类覆盖以注入自己的逻辑 Worker（按服务分模块的正规扩展点）。
    /// 默认返回 DefaultWorkerLogic；调用发生在配置段与编号清单加载之后，
    /// 因此子类可用 Runtime() / Catalog() 做构造注入。
    ///
    /// 多逻辑 Worker：框架按 config.yml 的 worker.<service>（默认 1）创建
    /// shard_count 个 Normal Worker，逐个调用本函数（shard_index 从 0 开始）。
    /// 每个 shard 的 OnStartup 在各自 Worker 线程内执行，可安全注册该片的
    /// 网络处理器（自动按当前 Worker 归位）与 NATS 分片槽位。
    virtual std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                                size_t shard_count);

    /// 本服务当前创建的逻辑 Worker 数（>=1）。
    size_t WorkerShardCount() const { return worker_shard_count_; }

public:
    /// 启动参数声明的组号（-g，默认 1）。仅 game/gateway 会据此写 etcd 组键。
    int Group() const { return group_; }
    /// 启动参数声明的机器权重（-w，默认 1）。仅 game 上报并参与 db 动态选组/选闲。
    int Weight() const { return weight_; }

    static constexpr int kDefaultGroup  = 1;
    static constexpr int kDefaultWeight = 1;
    static constexpr int kMaxGroupId    = 100;
    static constexpr int kMaxWeight     = 100;

    /// 新增配置段、编号清单、etcd 注册器（供子类 WorkerLogic 读取/注入）。
    const gb::config::RuntimeConfig&         Runtime() const { return runtime_; }
    std::shared_ptr<gb::net::MessageCatalog> Catalog() const { return catalog_; }
    /// etcd 服务注册器（实际类型 gb::ServiceRegistry；由装配层提供，未装配时为空）。
    void*                                    Registry() { return assembly_ ? assembly_->Registry() : nullptr; }

protected:
    /// ── 停止序列（均可重复调用，内部用阶段标志保证只执行一次）──
    /// 启动失败路径用：只停管理面与 TCP Server，不触碰尚未建立的中间件。
    void StopAdminAndServer();
    /// 停止运行期端点：Lua watcher / admin / 中间件连接 / TCP Server，按依赖顺序执行。
    void StopRuntimeEndpoints();
    /// 释放运行期资源：admin 实例、etcd 注册器、NATS 订阅、共享 IO 池。
    void ReleaseRuntimeResources();

    /// 从 config.yml / message_ids.yml 加载纯结构配置（失败直接启动失败）。
    bool BootstrapConfig();
    /// 尽力连接 NATS / etcd 并注册本实例；外部依赖不可达时只告警不阻断启动。
    void BootstrapServices();

protected:
    std::unique_ptr<gb::Server> server_;
    /// 声明了 kcp 端点的服务额外起的 KCP 监听（与 TCP 共用 NetworkManager 处理器表）。
    std::unique_ptr<gb::Server> kcp_server_;
    /// 命令行参数解析/校验失败原因（非空时 OnInit 直接失败返回）
    std::string cli_error_;
    /// 日志配置解析失败原因（非空时 OnInit 失败返回）
    std::string log_cfg_error_;
    /// 进程内运维管理面（admin HTTP，监听 GB_BIND_IP）；未配置时不创建
    std::unique_ptr<gb::AdminServer> admin_server_;
    /// Server 启动成功且 OnServerInit 通过后置 true；/readyz 依赖该状态
    std::atomic<bool> server_started_{false};
    /// 停止序列阶段标志：保证 OnStopNetwork / OnCleanup 重复调用不产生副作用
    std::atomic<bool> endpoints_stopped_{false};
    std::atomic<bool> resources_released_{false};
    /// 结构配置（service_types 反查 / virtual_nodes / blacklist / heartbeat / player_route / worker）
    gb::config::RuntimeConfig runtime_;
    /// 消息编号清单（message_ids.yml，C++ / Go 共用）
    std::shared_ptr<gb::net::MessageCatalog> catalog_;
    /// 上层装配钩子（中间件连接/注册/释放）；由 gb_assembly 注入，未注入时为空
    std::unique_ptr<gb::ServerAssembly> assembly_;
    /// 本服务的逻辑 Worker 数（config.yml worker.<service>，启动时固定）
    size_t worker_shard_count_{1};
    /// 启动参数 -g / -w（分组与权重不再写 config.yml）
    int    group_{kDefaultGroup};
    int    weight_{kDefaultWeight};
};
} // export
