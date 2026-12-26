#pragma once
#include "app/app.h"
#include "worker/worker_logic_interface.h"
#include "network/io/server.h"
#include "network/manager/network_manager.h"
#include "network/router/message_catalog.h"
#include "misc/runtime_config.h"
#include "middleware/etcd/service_registry.h"
#include "observability/admin_server.h"
#include <atomic>
#include <memory>
#include <string>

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
    /// @param argc,argv  来自 main()。期望 -t <type_value> -r <res_path>
    ServerApp(int argc, char* argv[]);
    virtual ~ServerApp() = default;

protected:
    // App 生命周期覆写
    virtual int OnInit() override;
    virtual int OnStartup() override;
    virtual void OnStopNetwork() override;
    virtual int OnCleanup() override;
    virtual int OnUnInit() override;
    /// 读取 config.yml 的 log: 段，按 logs/<service>/<service><实例号>_<时间戳>.log 落盘
    virtual GbLogOptions BuildLogOptions() override;

    /// 子类可重写以注册自定义的 Listen/Register 处理器。
    /// 在 OnInit() 中，Worker 创建之后、Server::Start() 之后调用
    /// （此时 server_->GetIoServicePool() 已可用，可共享 IO 池的 io_context）。
    virtual int OnServerInit() { return 0; }

    /// 子类覆盖以注入自己的逻辑 Worker（按服务分模块的正规扩展点）。
    /// 默认返回 DefaultWorkerLogic；调用发生在配置段与编号清单加载之后，
    /// 因此子类可用 Runtime() / Catalog() 做构造注入。
    virtual std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic();

    /// 新增配置段、编号清单、etcd 注册器（供子类 WorkerLogic 读取/注入）。
    const gb::config::RuntimeConfig&         Runtime() const { return runtime_; }
    std::shared_ptr<gb::net::MessageCatalog> Catalog() const { return catalog_; }
    gb::ServiceRegistry*                     Registry() { return &registry_; }

protected:
    /// 从 config.yml / message_ids.yml 加载纯结构配置（失败直接启动失败）。
    bool BootstrapConfig();
    /// 尽力连接 NATS / etcd 并注册本实例；外部依赖不可达时只告警不阻断启动。
    void BootstrapServices();

protected:
    std::unique_ptr<gb::Server> server_;
    /// 命令行参数解析/校验失败原因（非空时 OnInit 直接失败返回）
    std::string cli_error_;
    /// 日志配置解析失败原因（非空时 OnInit 失败返回）
    std::string log_cfg_error_;
    /// 进程内运维管理面（admin HTTP，监听 GB_BIND_IP）；未配置时不创建
    std::unique_ptr<gb::AdminServer> admin_server_;
    /// Server 启动成功且 OnServerInit 通过后置 true；/readyz 依赖该状态
    std::atomic<bool> server_started_{false};
    /// 新增配置段（groups / message_routes / blacklist / heartbeat / player_route）
    gb::config::RuntimeConfig runtime_;
    /// 消息编号清单（message_ids.yml，C++ / Go 共用）
    std::shared_ptr<gb::net::MessageCatalog> catalog_;
    /// etcd 结构化注册器（lease + keepalive + 组键）
    gb::ServiceRegistry registry_;
};
