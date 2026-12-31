// ============================================================================
// gb.middleware.redis : runtime — 进程级 Redis 运行时（所有 C++ 服务直连读写入口）
// ============================================================================
module;
#include <asio.hpp>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>

export module gb.middleware.redis : runtime;
import gb.net.base;
import :config;
import :connection;
import :pool;
export {
namespace gb
{
// ============================================================================
// cpp_services/component/middleware/redis/redis-runtime.cppm — 进程级 Redis 运行时
//
// 所有 C++ 服务（db / game / scene / gateway）在启动时由 assembly 统一按 config.yml 的
// `redis:` 段初始化一个连接池，业务代码直接读写缓存，不再经 db 中转。
//
// 约定：
//   - 连接池异步建连、断线自动重连；初始化失败（配置非法/IO 上下文未就绪）不阻断非 db 服务启动，
//     此时 GetConnection() 返回 nullptr，调用方按“缓存依赖不可用”处理（不得当成数据不存在）；
//   - 回调运行在 Redis/共享 IO 线程；需要访问 Worker 线程状态时，调用方自行 Post 回对应 Worker
//     （与 MongoManager / RouteStore 的约定一致）；
//   - 生命周期：ServerApp 启动 → assembly::OnServicesReady 调 InitFromConfig；
//     停服 → assembly::OnStopEndpoints 调 Close（在 IO 线程停止之前）。
//   - Lua 侧 redis.* 同样复用本连接池：服务启动后脚本无需再显式 redis.Connect。
// ============================================================================
class RedisRuntime
{
public:
    static RedisRuntime& Instance();

    /// 按 config.yml 的 redis: 段异步初始化连接池（幂等：已初始化直接返回 true）。
    /// 需要 ProcessIoContext 已就绪（ServerApp 启动后由 assembly 调用）。
    bool InitFromConfig(std::string& err);

    /// 按显式配置初始化（幂等）。fallback_io 在 ProcessIoContext 未就绪时使用（单测/工具）。
    bool Init(const RedisConfig& cfg, Asio::io_context& fallback_io, std::string& err);

    /// 关闭连接池并释放（停服阶段、IO 线程停止前调用；可重复调用）。
    void Close();

    bool IsInitialized() const;
    bool IsHealthy() const;
    int  ConnectionCount() const;

    /// 取一条可用连接（round-robin）；未初始化或暂时没有健康连接返回 nullptr。
    RedisConnection* GetConnection();

    /// 连接池指针（供按池注入的组件使用，例如 db 的 AuthService / RouteStore / SceneStore）。
    RedisConnectionPool* Pool();

private:
    RedisRuntime() = default;
    ~RedisRuntime();

    RedisRuntime(const RedisRuntime&)            = delete;
    RedisRuntime& operator=(const RedisRuntime&) = delete;

    mutable std::mutex                   mutex_;
    std::unique_ptr<RedisConnectionPool> pool_;
    RedisConfig                          config_;
    bool                                 initialized_{false};
};

} // namespace gb
} // export
