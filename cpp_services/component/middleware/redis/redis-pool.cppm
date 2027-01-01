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

    /// 关闭所有连接并清空池。
    void CloseAll();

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
};
} // export
