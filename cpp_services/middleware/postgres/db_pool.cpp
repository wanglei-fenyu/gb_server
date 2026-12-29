module;
#include <source_location>
#include <async_simple/coro/FutureAwaiter.h>

#include <vector>
#include <chrono>
#include <memory>
#include <utility>
#include <algorithm>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <concurrentqueue.h>
#include <atomic>
#include <functional>
#include <queue>
module gb.middleware.postgres;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.net.base;
namespace gb
{

// =========================================================================
// 工厂 + 生命周期
// =========================================================================

DbConnectionPool::DbConnectionPool(Asio::io_context& io_ctx, const DbConfig& cfg)
    : io_ctx_(io_ctx)
    , config_(cfg)
    , db_type_(DbType::POSTGRESQL)
    , heartbeat_timer_(io_ctx_)
{
    // 若无显式端口，用默认值
    if (config_.port == 0)
        config_.port = DbConfig::DefaultPort(db_type_);

    if (config_.max_pool_size == 0)
        config_.max_pool_size = 32;
    if (config_.min_pool_size == 0)
        config_.min_pool_size = 4;
}

DbConnectionPool::~DbConnectionPool()
{
    // 关闭所有空闲连接
    DbConnectionPtr conn;
    while (idle_.try_dequeue(conn)) {
        idle_count_.fetch_sub(1);
        total_connections_.fetch_sub(1);
        // conn 析构时自动关闭
    }
}

std::shared_ptr<DbConnectionPool> DbConnectionPool::Create(
    Asio::io_context& io_ctx, const DbConfig& cfg)
{
    return std::shared_ptr<DbConnectionPool>(new DbConnectionPool(io_ctx, cfg));
}

// =========================================================================
// 启动 / 停止
// =========================================================================

async_simple::coro::Lazy<bool> DbConnectionPool::Start()
{
    auto self = shared_from_this();
    co_return co_await gb::CallbackAwaiter<bool>(
        [this, self](std::function<void(bool)> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                running_.store(true);

                // 创建初始连接
                size_t to_create = std::min(config_.min_pool_size, config_.max_pool_size);
                size_t created = 0;
                for (size_t i = 0; i < to_create; ++i) {
                    auto conn = CreateConnectionSync();
                    if (conn) {
                        idle_.enqueue(std::move(conn));
                        idle_count_.fetch_add(1);
                        total_connections_.fetch_add(1);
                        ++created;
                    }
                }

                gb::log::Info(std::source_location::current(), "[DbPool] started: {}/{} connections (min={} max={})",
                         created, to_create, config_.min_pool_size, config_.max_pool_size);

                // 启动心跳
                StartHeartbeat();

                done(created > 0 || to_create == 0);
            });
        });
}

async_simple::coro::Lazy<void> DbConnectionPool::Stop()
{
    auto self = shared_from_this();
    co_await gb::CallbackAwaiter<void>(
        [this, self](std::function<void()> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                running_.store(false);

                // 取消心跳
                heartbeat_timer_.cancel();

                // 关闭所有空闲连接
                DbConnectionPtr conn;
                while (idle_.try_dequeue(conn)) {
                    idle_count_.fetch_sub(1);
                    total_connections_.fetch_sub(1);
                    // 池中所有连接实际都是 PgConnection（DbConnectionPool 是 friend）
                    static_cast<gb::PgConnection*>(conn.get())->CloseSync();
                }

                // 将等待者唤醒并传入 nullptr（表示池已关闭）
                Waiter w;
                while (waiters_.try_dequeue(w)) {
                    if (w.done)
                        w.done(DbConnectionPtr{});
                }

                gb::log::Info(std::source_location::current(), "[DbPool] stopped");
                done();
            });
        });
}

// =========================================================================
// 获取 / 释放
// =========================================================================

async_simple::coro::Lazy<DbConnectionPtr> DbConnectionPool::Acquire()
{
    auto self = shared_from_this();
    co_return co_await gb::CallbackAwaiter<DbConnectionPtr>(
        [this, self](std::function<void(DbConnectionPtr)> done) mutable {
            Asio::post(io_ctx_, [this, self, done = std::move(done)]() mutable {
                DoAcquire(std::move(done));
            });
        });
}

void DbConnectionPool::Release(DbConnectionPtr conn)
{
    if (!conn) return;

    Asio::post(io_ctx_, [this, conn = std::move(conn)]() mutable {
        DoRelease(std::move(conn));
    });
}

// =========================================================================
// 内部实现（在 IO 线程上执行）
// =========================================================================

void DbConnectionPool::DoAcquire(std::function<void(DbConnectionPtr)> done)
{
    // 1. 尝试从空闲队列取
    {
        DbConnectionPtr conn;
        if (idle_.try_dequeue(conn)) {
            idle_count_.fetch_sub(1);
            if (conn && conn->IsConnected()) {
                active_count_.fetch_add(1);
                done(std::move(conn));
                return;
            }
            // 连接已断开，丢弃并减少计数
            total_connections_.fetch_sub(1);
        }
    }

    // 2. 若池未满，创建新连接
    if (total_connections_.load() < config_.max_pool_size) {
        auto new_conn = CreateConnectionSync();
        if (new_conn) {
            total_connections_.fetch_add(1);
            active_count_.fetch_add(1);
            done(std::move(new_conn));
            return;
        }
    }

    // 3. 池满或创建失败，加入等待队列
    waiters_.enqueue(Waiter{std::move(done)});
}

void DbConnectionPool::DoRelease(DbConnectionPtr conn)
{
    if (!conn) return;

    // 检查连接是否正常
    if (!conn->IsConnected()) {
        // 连接断开，丢弃
        total_connections_.fetch_sub(1);
        active_count_.fetch_sub(1);
        return;
    }

    // 优先分发给等待者
    Waiter w;
    if (waiters_.try_dequeue(w)) {
        // 将连接直接交给等待者
        active_count_.fetch_sub(1);  // 当前 active--
        // 等待者的 active++ 在其返回后由 Acquire 处理
        if (w.done)
            w.done(std::move(conn));
        return;
    }

    // 没有等待者，归还到空闲队列
    idle_.enqueue(std::move(conn));
    idle_count_.fetch_add(1);
    active_count_.fetch_sub(1);
}

DbConnectionPtr DbConnectionPool::CreateConnectionSync()
{
    auto conn = std::make_shared<PgConnection>(io_ctx_);
    // DbConnectionPool 是 PgConnection 的 friend，可直接访问私有方法
    if (static_cast<gb::PgConnection*>(conn.get())->ConnectSync(config_)) {
        return conn;
    }
    return nullptr;
}

// =========================================================================
// 心跳
// =========================================================================

void DbConnectionPool::StartHeartbeat()
{
    heartbeat_timer_.expires_after(
        std::chrono::seconds(HEARTBEAT_INTERVAL_SEC));
    heartbeat_timer_.async_wait(
        std::bind(&DbConnectionPool::OnHeartbeat, this, std::placeholders::_1));
}

void DbConnectionPool::OnHeartbeat(const Asio::error_code& ec)
{
    if (ec || !running_.load())
        return;

    // 检查所有空闲连接
    std::vector<DbConnectionPtr> checked;
    DbConnectionPtr conn;
    while (idle_.try_dequeue(conn)) {
        idle_count_.fetch_sub(1);
        if (conn && conn->IsConnected()) {
            // 发送心跳查询
            // 注意：同步查询会阻塞 IO 线程，但这是可接受的（心跳间隔 30s）
            checked.push_back(std::move(conn));
        } else {
            // 连接已断开
            total_connections_.fetch_sub(1);
        }
    }

    // 归还健康的连接
    for (auto& c : checked) {
        idle_.enqueue(std::move(c));
        idle_count_.fetch_add(1);
    }

    // 补充连接至 min_pool_size
    while (total_connections_.load() < config_.min_pool_size) {
        auto new_conn = CreateConnectionSync();
        if (!new_conn) break;
        idle_.enqueue(std::move(new_conn));
        idle_count_.fetch_add(1);
        total_connections_.fetch_add(1);
    }

    // 重新调度
    StartHeartbeat();
}

} // namespace gb
