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
#include <vector>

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
//     停服阶段 1 → assembly::OnStopEndpoints 调 Close：断开连接并取消重连/定时器，
//     但把池与连接对象放进 retired 存储（业务组件持有的原始指针仍有效）；
//     停服阶段 4（Worker/NATS 已排空、IO 线程已停止）→ assembly::OnRelease 调 Release
//     真正释放 retired 对象。Release 必须在 IO 池销毁前调用。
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

    /// 停用连接池（停服阶段 1、IO 线程停止前调用；可重复调用）：
    /// 断开连接、取消重连/定时器，池与连接对象保留到 Release()，
    /// 保证仍持有 Pool()/GetConnection() 原始指针的组件在 Worker 排空前不会悬垂。
    void Close();

    /// 释放 Close() 保留的连接池与连接对象（停服阶段 4：Worker 已退出、IO 线程已停止）。
    /// 可重复调用；活跃池也一并释放（不经过 Close() 的断开屏障）。调用前必须保证 IO 线程已 join、
    /// 且 IO 池对象仍存活（跳过连接析构的 IO 屏障，直接在主线程清理）。
    void Release();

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
    /// Close() 停用但尚未释放的池（Release() 统一清理）；防止原始指针在使用方排空前悬垂。
    std::vector<std::shared_ptr<RedisConnectionPool>>       retired_pools_;
    RedisConfig                                            config_;
};

} // namespace gb
} // export
