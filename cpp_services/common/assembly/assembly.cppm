// ============================================================================
// gb.assembly — 头文件合并模块（S7）
// 源：common/app/server_assembly_default.h
// ============================================================================
module;
#include <string>

export module gb.assembly;
export import gb.middleware.etcd;
export import gb.runtime.app;
export {
namespace gb::assembly
{

/// gb_assembly 提供的默认装配：连接 NATS、注册 etcd、初始化 MongoDB、
/// 关闭中间件常驻操作等；行为与拆分前 ServerApp 内联实现一致。
class DefaultServerAssembly : public ServerAssembly
{
public:
    /// 构造即安装默认运行时注入（中间件钩子、Worker 恢复钩子、Lua 绑定引导），
    /// 保证 App::Init 初始化 main worker 之前注入点已就绪；幂等。
    DefaultServerAssembly();

    bool OnPreInit(ServerApp& app, std::string& err) override;
    void OnServicesReady(ServerApp& app) override;
    void OnWorkersStarted(ServerApp& app) override;
    void OnStopEndpoints(ServerApp& app) override;
    void OnRelease(ServerApp& app) override;

    void* Registry() override { return &registry_; }

private:
    ServiceRegistry registry_;
};

/// 安装默认运行时注入点（中间件钩子 / Worker 恢复 / Lua 绑定注册表）；幂等。
void InstallMiddlewareRuntimeHooks();

} // namespace gb::assembly

} // export
