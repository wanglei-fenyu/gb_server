#pragma once
#include "app/app.h"
#include "worker/worker_logic_interface.h"
#include "network/io/server.h"
#include "network/manager/network_manager.h"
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
    /// 读取 server_config.xml <log> 配置日志（缺省时按 APP_TYPE 命名 log4/<app>.log）
    virtual GbLogOptions BuildLogOptions() override;

    /// 子类可重写以注册自定义的 Listen/Register 处理器。
    /// 在 OnInit() 中，Worker 创建之后、Server::Start() 之后调用
    /// （此时 server_->GetIoServicePool() 已可用，可共享 IO 池的 io_context）。
    virtual int OnServerInit() { return 0; }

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
};
