// ============================================================================
// gb.runtime.redis — 进程级 Redis 运行时（所有 C++ 服务直连读写入口）
// 分片：无（单接口单元 + 实现单元 redis-runtime.cpp）
// 分层：L3 runtime → 依赖 L2 gb.middleware.redis（连接池/配置/命令类型），对外重新导出；
//       gateway/game/scene/db 的 Handler 只 import gb.runtime.redis 即可直连读写。
// ============================================================================
module;
#include <asio.hpp>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>

export module gb.runtime.redis;
export import gb.middleware.redis;
import gb.net.base;
export {
namespace gb
{
// ============================================================================
// cpp_services/runtime/redis/redis.cppm — 进程级 Redis 运行时
//
// 所有 C++ 服务（db / game / scene / gateway）在启动时由 assembly 统一按 config.yml 的
// `redis:` 段初始化一个连接池，业务代码直接读写缓存，不再经 db 中转。
// 连接池本身（RedisConnectionPool/RedisConnection/RedisConfig）属于 component/middleware/redis，
// 这里只负责“进程级单例 + 生命周期 + 统一取连接入口”（运行时层）。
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

    /// 初始化/关闭互斥；热路径（GetConnection / 查询）只读原子快照，不加锁。
    mutable std::mutex                                     mutex_;
    std::atomic<std::shared_ptr<RedisConnectionPool>>      pool_{nullptr};
    RedisConfig                                            config_;
};

} // namespace gb
} // export
