#pragma once
#include <string>

class ServerApp;

namespace gb
{

class ServiceRegistry;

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

    /// etcd 服务注册器；未装配时返回 nullptr。
    virtual ServiceRegistry* Registry() { return nullptr; }
};

} // namespace gb
