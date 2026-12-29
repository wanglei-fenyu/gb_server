#pragma once
#include <string>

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

namespace assembly
{

/// 把 gb_runtime 的 Worker / 路由 / 定时器适配为中间件注入点
/// （NatsRuntimeHooks / EtcdRuntimeHooks）。幂等，进程内只生效一次。
///
/// 由 DefaultServerAssembly::OnPreInit 自动调用；不带 ServerAssembly 的入口
/// （如 Lua 测试 runner 直接初始化 main worker）需在 worker 就绪后显式调用，
/// 否则中间件回调会退化为在当前线程内联执行。
void InstallMiddlewareRuntimeHooks();

} // namespace assembly

} // namespace gb
