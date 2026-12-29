#pragma once
#include "app/server_assembly.h"
#include "middleware/etcd/service_registry.h"

namespace gb::assembly
{

/// gb_assembly 提供的默认装配：连接 NATS、注册 etcd、初始化 MongoDB、
/// 关闭中间件常驻操作等；行为与拆分前 ServerApp 内联实现一致。
class DefaultServerAssembly : public ServerAssembly
{
public:
    bool OnPreInit(ServerApp& app, std::string& err) override;
    void OnServicesReady(ServerApp& app) override;
    void OnWorkersStarted(ServerApp& app) override;
    void OnStopEndpoints(ServerApp& app) override;
    void OnRelease(ServerApp& app) override;

    ServiceRegistry* Registry() override { return &registry_; }

private:
    ServiceRegistry registry_;
};

} // namespace gb::assembly
