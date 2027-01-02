// ============================================================================
// gb.middleware.redis : pool — RedisConnectionPool 连接池
// ============================================================================
module;
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <vector>
#include <memory>
#include <atomic>
#include <cstddef>
#include <mutex>

export module gb.middleware.redis : pool;
import gb.base.define;
import gb.base.log;
import gb.net.base;
import :config;
import :value;
import :connection;
export {
/// Redis 连接池（线程安全，round-robin）。
///
/// 使用方式：
/// @code
///   RedisConnectionPool pool(io_ctx);
///   pool.Init(config);
///   auto* conn = pool.GetConnection();
///   conn->AsyncSet("key", "value", cb);
/// @endcode
///
/// io_context 应由 IoServicePool 中的 IoWorker 运行。
/// 连接池不创建或管理 io_context 线程。
///
class RedisConnectionPool
{
public:
    explicit RedisConnectionPool(Asio::io_context& io_ctx);
    ~RedisConnectionPool();

    // 禁用拷贝
    RedisConnectionPool(const RedisConnectionPool&) = delete;
    RedisConnectionPool& operator=(const RedisConnectionPool&) = delete;

    /// 初始化连接池（同步建立全部连接）。创建 pool_size 条连接并全部尝试连接。
    /// 每条连接启用自动重连：失败/断线后在后台指数退避重试直到连上。
    /// @return true 表示至少有一条连接立即连接成功（失败时池仍会在后台自愈）。
    bool Init(const RedisConfig& cfg);

    /// 异步初始化连接池：立即返回，每条连接后台建连，失败自动重试（GetConnection 仅在已连接时返回）。
    void InitAsync(const RedisConfig& cfg);

    /// 静默：断开所有连接并取消自动重连/定时器，但保留连接对象（不确定析构）。
    /// 用于停服阶段 1：对外不再提供连接（GetConnection 返回 nullptr），
    /// 仍持有原始 RedisConnection*/RedisConnectionPool* 的组件在 Worker 排空前不会悬垂。
    /// 连接对象在 CloseAll() 或池析构时释放。
    void Quiesce();

    /// 关闭所有连接并清空池（同时释放 Quiesce() 保留的连接对象）。
    /// 必须在所有使用原始连接指针的 Worker/IO 线程停止后调用（停服阶段 4）。
    void CloseAll();

    /// 停服阶段 4 专用：IO 线程已停止时释放全部连接（含 Quiesce() 保留的快照）。
    /// 与 CloseAll 的区别：连接析构跳过 IO 线程屏障并直接清理，不等待已退出的 IO 线程。
    /// 调用方必须保证这些连接所属的 io_context 已无运行线程。
    void ReleaseOnStoppedIo();

    /// 获取一条连接（round-robin）。
    /// @return 有效连接指针，或 nullptr（池为空 / 所有连接断开）。
    RedisConnection* GetConnection();

    /// 检查连接池状态。
    bool IsHealthy() const;

    /// 返回连接总数。
    int Size() const;

    /// 返回健康（已连接）的连接数。
    int CountHealthy() const;

private:
    using ConnectionList = std::vector<std::shared_ptr<RedisConnection>>;
    using ConnectionSnapshot = std::shared_ptr<const ConnectionList>;

    /// 只读加载当前连接快照；热路径（GetConnection）不加锁。
    ConnectionSnapshot LoadConnections() const;
    /// 原子发布新的连接列表（Init / InitAsync / CloseAll 使用）。
    void StoreConnections(ConnectionList list);

    Asio::io_context&                        io_ctx_;
    std::atomic<ConnectionSnapshot>          connections_{std::make_shared<const ConnectionList>()};
    std::atomic<size_t>                      next_index_{0};
    RedisConfig                              config_;
    /// Quiesce() 摘下的连接快照（保持连接对象存活到 CloseAll/析构）。
    std::mutex                               retired_mutex_;
    std::vector<ConnectionSnapshot>          retired_;
};
} // export
