#include "middleware/mongodb/mongo_manager.h"

#include "define/define.h"
#include "log/log.h"
#include "observability/metric_middleware.h"

#include <asio/thread_pool.hpp>
#include <asio/post.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/exception/exception.hpp>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <mongocxx/options/replace.hpp>
#include <mongocxx/client.hpp>
#include <mongocxx/collection.hpp>
#include <mongocxx/database.hpp>
#include <mongocxx/exception/exception.hpp>
#include <mongocxx/instance.hpp>
#include <mongocxx/options/find.hpp>
#include <mongocxx/options/update.hpp>
#include <mongocxx/pool.hpp>
#include <mongocxx/uri.hpp>

#include <atomic>
#include <mutex>
#include <utility>

namespace gb
{

namespace
{

const char* ErrorText(int code)
{
    switch (code)
    {
    case MongoError::Ok:             return "";
    case MongoError::NotInitialized: return "mongodb not initialized";
    case MongoError::QueueFull:      return "mongodb op queue full";
    case MongoError::Closed:         return "mongodb shutting down";
    case MongoError::InvalidArg:     return "invalid argument";
    default:                         return "mongodb error";
    }
}

MongoStatus MakeError(int code)
{
    return MongoStatus{code, ErrorText(code)};
}

MongoStatus MakeInvalid(std::string msg)
{
    return MongoStatus{MongoError::InvalidArg, std::move(msg)};
}

/// 入队前校验 db / coll；失败时填 err 并返回 false（错误立即回调，不进 op 线程）。
bool ValidateTarget(const std::string& db, const std::string& coll, std::string& err)
{
    return ValidateDatabaseName(db, err) && ValidateCollectionName(coll, err);
}

} // namespace

// ── 内部实现 ──────────────────────────────────────────────────────────────

struct PoolState
{
    MongoConfig                    cfg;
    std::string                    uri;
    std::unique_ptr<mongocxx::pool> pool;
};

struct MongoManager::Impl
{
    // instance 必须早于 pool 构造、晚于 pool 销毁；声明在最前，析构顺序保证最后释放。
    mongocxx::instance instance_;

    mutable std::mutex                  mu;
    std::shared_ptr<PoolState>          state;
    std::shared_ptr<Asio::thread_pool>  op_pool;
    std::atomic<bool>                   accepting{false};
    std::atomic<int>                    pending{0};
    std::atomic<bool>                   connected{false};
    int                                 queue_capacity{256};
    gb::metrics::MongoMetrics           metrics;

    ~Impl()
    {
        Shutdown();
    }

    void Shutdown()
    {
        std::shared_ptr<Asio::thread_pool>  pool;
        std::shared_ptr<PoolState>          st;
        {
            std::lock_guard<std::mutex> lock(mu);
            accepting.store(false);
            pool = std::move(op_pool);
            st   = std::move(state);
        }
        if (pool)
            pool->join(); // 排空所有已入队任务
        st.reset();
        pool.reset();
        connected.store(false);
        metrics.SetConnected(false);
        metrics.SetQueueDepth(0);
    }

    /// 入队；返回 MongoError 码（Ok 表示已提交到 op 线程）。
    int Enqueue(std::function<void(std::shared_ptr<PoolState>)> task)
    {
        std::shared_ptr<Asio::thread_pool> pool;
        std::shared_ptr<PoolState>         st;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!accepting.load() || !state || !op_pool)
                return state ? MongoError::Closed : MongoError::NotInitialized;
            if (pending.load() >= queue_capacity)
                return MongoError::QueueFull;
            pending.fetch_add(1);
            pool = op_pool;
            st   = state;
        }
        metrics.SetQueueDepth(pending.load());
        Asio::post(*pool, [this, st, task = std::move(task)]() mutable {
            metrics.OnOp();
            task(st);
            const int left = pending.fetch_sub(1) - 1;
            metrics.SetQueueDepth(left);
        });
        return MongoError::Ok;
    }

    /// 在 op 线程获取连接并执行 fn；捕获驱动/BSON/标准异常为 MongoStatus。
    template <typename Fn>
    static MongoStatus WithClient(PoolState& st, Fn&& fn)
    {
        try
        {
            auto entry = st.pool->acquire();
            fn(*entry);
            return {};
        }
        catch (const mongocxx::exception& e)
        {
            return MongoStatus{MongoError::DriverError, std::string("mongodb: ") + e.what()};
        }
        catch (const bsoncxx::exception& e)
        {
            return MongoStatus{MongoError::DriverError, std::string("bson: ") + e.what()};
        }
        catch (const std::exception& e)
        {
            return MongoStatus{MongoError::DriverError, e.what()};
        }
    }

    /// 同步执行：在调用线程直接取池连接执行 fn（不经过 op 线程池，不计队列深度）。
    /// 未初始化 / 正在关闭时直接返回错误；驱动异常由 WithClient 收敛为 MongoStatus。
    template <typename Fn>
    MongoStatus RunSync(Fn&& fn)
    {
        std::shared_ptr<PoolState> st;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!state)
                return MakeError(MongoError::NotInitialized);
            if (!accepting.load())
                return MakeError(MongoError::Closed);
            st = state;
        }
        MongoStatus status = WithClient(*st, std::forward<Fn>(fn));
        metrics.OnOp();
        if (!status.ok())
            metrics.OnOpError();
        return status;
    }

    static mongocxx::options::find ToFindOptions(const MongoFindOptions& opts)
    {
        mongocxx::options::find fo;
        if (opts.limit > 0)
            fo.limit(opts.limit);
        if (opts.skip > 0)
            fo.skip(opts.skip);
        if (opts.sort)
            fo.sort(opts.sort->view());
        if (opts.projection)
            fo.projection(opts.projection->view());
        return fo;
    }
};

namespace
{

template <typename T, typename Start>
async_simple::coro::Lazy<std::pair<MongoStatus, T>> CoCall(Start&& start)
{
    async_simple::Promise<std::pair<MongoStatus, T>> promise;
    auto future = promise.getFuture();
    start([promise = std::move(promise)](MongoStatus status, T value) mutable {
        promise.setValue(std::make_pair(std::move(status), std::move(value)));
    });
    co_return co_await std::move(future);
}

} // namespace

// ── 生命周期 ──────────────────────────────────────────────────────────────

MongoManager::MongoManager() : impl_(std::make_unique<Impl>()) {}

MongoManager::~MongoManager() = default;

bool MongoManager::Init(const MongoConfig& cfg, std::string& err)
{
    auto& d = *impl_;
    std::lock_guard<std::mutex> lock(d.mu);

    if (d.state)
        return true; // 幂等：已初始化不重建

    if (cfg.host.empty())
    {
        err = "mongodb host is empty";
        return false;
    }
    if (cfg.port == 0)
    {
        err = "mongodb port is 0";
        return false;
    }
    if (cfg.pool_size < 1 || cfg.pool_size > 64)
    {
        err = "mongodb pool_size out of range 1..64";
        return false;
    }
    if (cfg.op_threads < 1 || cfg.op_threads > 16)
    {
        err = "mongodb op_threads out of range 1..16";
        return false;
    }
    if (cfg.queue_capacity < 1 || cfg.queue_capacity > 65536)
    {
        err = "mongodb queue_capacity out of range 1..65536";
        return false;
    }
    if (!cfg.password.empty() && cfg.user.empty())
    {
        err = "mongodb password is set but user is empty";
        return false;
    }

    try
    {
        auto st  = std::make_shared<PoolState>();
        st->cfg  = cfg;
        st->uri  = cfg.BuildUri();
        st->pool = std::make_unique<mongocxx::pool>(mongocxx::uri{st->uri});

        // 建连验证：同步 ping，失败则 fail-fast（受 server_selection_timeout_ms 约束）
        {
            auto entry = st->pool->acquire();
            auto admin = (*entry)["admin"];
            (void)admin.run_command(
                bsoncxx::builder::basic::make_document(bsoncxx::builder::basic::kvp("ping", 1)));
        }

        d.queue_capacity = cfg.queue_capacity;
        d.pending.store(0);
        d.op_pool = std::make_shared<Asio::thread_pool>(static_cast<size_t>(cfg.op_threads));
        d.state   = st;
        d.accepting.store(true);
        d.connected.store(true);
        d.metrics.SetConnected(true);
        LOG_INFO("MongoManager initialized: host={} port={} pool_size={} op_threads={}",
                 cfg.host, cfg.port, cfg.pool_size, cfg.op_threads);
        err.clear();
        return true;
    }
    catch (const std::exception& e)
    {
        err = std::string("mongodb init failed: ") + e.what();
        d.connected.store(false);
        d.metrics.SetConnected(false);
        return false;
    }
}

void MongoManager::Shutdown()
{
    impl_->Shutdown();
}

bool MongoManager::IsInitialized() const noexcept
{
    std::lock_guard<std::mutex> lock(impl_->mu);
    return static_cast<bool>(impl_->state);
}

bool MongoManager::IsConnected() const noexcept
{
    return impl_->connected.load();
}

MongoConfig MongoManager::Config() const
{
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->state ? impl_->state->cfg : MongoConfig{};
}

// ── 异步原语 ──────────────────────────────────────────────────────────────

void MongoManager::AsyncPing(std::function<void(MongoStatus)> cb)
{
    auto& d = *impl_;
    const int rc = d.Enqueue([&d, cb](std::shared_ptr<PoolState> st) mutable {
        MongoStatus status = Impl::WithClient(*st, [](mongocxx::client& client) {
            auto admin = client["admin"];
            (void)admin.run_command(
                bsoncxx::builder::basic::make_document(bsoncxx::builder::basic::kvp("ping", 1)));
        });
        if (!status.ok())
            d.metrics.OnOpError();
        cb(std::move(status));
    });
    if (rc != MongoError::Ok)
        cb(MakeError(rc));
}

void MongoManager::AsyncInsertOne(const std::string& db, const std::string& coll,
                                  bsoncxx::document::value doc, InsertCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), false);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, doc = std::move(doc), cb](std::shared_ptr<PoolState> st) mutable {
            bool inserted = false;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto res        = collection.insert_one(doc.view());
                inserted        = res.has_value();
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), inserted);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), false);
}

void MongoManager::AsyncFindOne(const std::string& db, const std::string& coll,
                                bsoncxx::document::value filter,
                                MongoFindOptions opts, DocCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), std::nullopt);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), opts = std::move(opts),
         cb](std::shared_ptr<PoolState> st) mutable {
            std::optional<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto res        = collection.find_one(filter.view(), Impl::ToFindOptions(opts));
                if (res.has_value())
                    out = std::move(*res);
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), std::move(out));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), std::nullopt);
}

void MongoManager::AsyncFind(const std::string& db, const std::string& coll,
                             bsoncxx::document::value filter,
                             MongoFindOptions opts, DocsCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), opts = std::move(opts),
         cb](std::shared_ptr<PoolState> st) mutable {
            std::vector<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto cursor     = collection.find(filter.view(), Impl::ToFindOptions(opts));
                for (const auto& doc : cursor)
                    out.emplace_back(doc);
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), std::move(out));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
}

void MongoManager::AsyncCount(const std::string& db, const std::string& coll,
                              bsoncxx::document::value filter, CountCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), 0);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter),
         cb](std::shared_ptr<PoolState> st) mutable {
            int64_t count = 0;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                count           = collection.count_documents(filter.view());
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), count);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), 0);
}

void MongoManager::AsyncUpdateOne(const std::string& db, const std::string& coll,
                                  bsoncxx::document::value filter,
                                  bsoncxx::document::value update, bool upsert, UpdateCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), update = std::move(update), upsert,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoUpdateResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::update uo;
                if (upsert)
                    uo.upsert(true);
                auto res = collection.update_one(filter.view(), update.view(), uo);
                if (res.has_value())
                {
                    out.matched  = res->matched_count();
                    out.modified = res->modified_count();
                    out.upserted = res->upserted_id().has_value();
                }
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), out);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
}

void MongoManager::AsyncUpdateMany(const std::string& db, const std::string& coll,
                                   bsoncxx::document::value filter,
                                   bsoncxx::document::value update, bool upsert, UpdateCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), update = std::move(update), upsert,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoUpdateResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::update uo;
                if (upsert)
                    uo.upsert(true);
                auto res = collection.update_many(filter.view(), update.view(), uo);
                if (res.has_value())
                {
                    out.matched  = res->matched_count();
                    out.modified = res->modified_count();
                    out.upserted = res->upserted_id().has_value();
                }
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), out);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
}

void MongoManager::AsyncReplaceOne(const std::string& db, const std::string& coll,
                                   bsoncxx::document::value filter,
                                   bsoncxx::document::value replacement, bool upsert, UpdateCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), replacement = std::move(replacement), upsert,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoUpdateResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::replace ro;
                if (upsert)
                    ro.upsert(true);
                auto res = collection.replace_one(filter.view(), replacement.view(), ro);
                if (res.has_value())
                {
                    out.matched  = res->matched_count();
                    out.modified = res->modified_count();
                    out.upserted = res->upserted_id().has_value();
                }
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), out);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
}

void MongoManager::AsyncUpsert(const std::string& db, const std::string& coll,
                               bsoncxx::document::value filter,
                               bsoncxx::document::value update, UpdateCb cb)
{
    AsyncUpdateOne(db, coll, std::move(filter), std::move(update), true, std::move(cb));
}

void MongoManager::AsyncDeleteOne(const std::string& db, const std::string& coll,
                                  bsoncxx::document::value filter, CountCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), 0);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter),
         cb](std::shared_ptr<PoolState> st) mutable {
            int64_t deleted = 0;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto res        = collection.delete_one(filter.view());
                if (res.has_value())
                    deleted = res->deleted_count();
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), deleted);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), 0);
}

void MongoManager::AsyncDeleteMany(const std::string& db, const std::string& coll,
                                   bsoncxx::document::value filter, CountCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), 0);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter),
         cb](std::shared_ptr<PoolState> st) mutable {
            int64_t deleted = 0;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto res        = collection.delete_many(filter.view());
                if (res.has_value())
                    deleted = res->deleted_count();
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), deleted);
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), 0);
}

void MongoManager::AsyncRunCommand(const std::string& db, bsoncxx::document::value command,
                                   DocCb cb)
{
    std::string verr;
    if (!ValidateDatabaseName(db, verr))
    {
        cb(MakeInvalid(verr), std::nullopt);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, command = std::move(command),
         cb](std::shared_ptr<PoolState> st) mutable {
            std::optional<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto database = client[db];
                out           = database.run_command(command.view());
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), std::move(out));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), std::nullopt);
}

// ── 同步接口（阻塞调用线程，仅供非 Worker 线程）──────────────────────────

MongoStatus MongoManager::SyncPing()
{
    return impl_->RunSync([](mongocxx::client& client) {
        auto admin = client["admin"];
        (void)admin.run_command(
            bsoncxx::builder::basic::make_document(bsoncxx::builder::basic::kvp("ping", 1)));
    });
}

std::pair<MongoStatus, bool> MongoManager::SyncInsertOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value doc)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), false};
    bool inserted = false;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto res        = collection.insert_one(doc.view());
        inserted        = res.has_value();
    });
    return {std::move(status), inserted};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>> MongoManager::SyncFindOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    MongoFindOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto res        = collection.find_one(filter.view(), Impl::ToFindOptions(opts));
        if (res.has_value())
            out = std::move(*res);
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, std::vector<bsoncxx::document::value>> MongoManager::SyncFind(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    MongoFindOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    std::vector<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto cursor     = collection.find(filter.view(), Impl::ToFindOptions(opts));
        for (const auto& doc : cursor)
            out.emplace_back(doc);
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, int64_t> MongoManager::SyncCount(const std::string& db,
                                                        const std::string& coll,
                                                        bsoncxx::document::value filter)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), 0};
    int64_t count = 0;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        count           = collection.count_documents(filter.view());
    });
    return {std::move(status), count};
}

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncUpdateOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update, bool upsert)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    MongoUpdateResult out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::update uo;
        if (upsert)
            uo.upsert(true);
        auto res = collection.update_one(filter.view(), update.view(), uo);
        if (res.has_value())
        {
            out.matched  = res->matched_count();
            out.modified = res->modified_count();
            out.upserted = res->upserted_id().has_value();
        }
    });
    return {std::move(status), out};
}

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncUpdateMany(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update, bool upsert)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    MongoUpdateResult out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::update uo;
        if (upsert)
            uo.upsert(true);
        auto res = collection.update_many(filter.view(), update.view(), uo);
        if (res.has_value())
        {
            out.matched  = res->matched_count();
            out.modified = res->modified_count();
            out.upserted = res->upserted_id().has_value();
        }
    });
    return {std::move(status), out};
}

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncReplaceOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value replacement, bool upsert)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    MongoUpdateResult out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::replace ro;
        if (upsert)
            ro.upsert(true);
        auto res = collection.replace_one(filter.view(), replacement.view(), ro);
        if (res.has_value())
        {
            out.matched  = res->matched_count();
            out.modified = res->modified_count();
            out.upserted = res->upserted_id().has_value();
        }
    });
    return {std::move(status), out};
}

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncUpsert(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update)
{
    return SyncUpdateOne(db, coll, std::move(filter), std::move(update), true);
}

std::pair<MongoStatus, int64_t> MongoManager::SyncDeleteOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), 0};
    int64_t deleted = 0;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto res        = collection.delete_one(filter.view());
        if (res.has_value())
            deleted = res->deleted_count();
    });
    return {std::move(status), deleted};
}

std::pair<MongoStatus, int64_t> MongoManager::SyncDeleteMany(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), 0};
    int64_t deleted = 0;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto res        = collection.delete_many(filter.view());
        if (res.has_value())
            deleted = res->deleted_count();
    });
    return {std::move(status), deleted};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>> MongoManager::SyncRunCommand(
    const std::string& db, bsoncxx::document::value command)
{
    std::string verr;
    if (!ValidateDatabaseName(db, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto database = client[db];
        out           = database.run_command(command.view());
    });
    return {std::move(status), std::move(out)};
}

// ── C++ 协程接口 ──────────────────────────────────────────────────────────

async_simple::coro::Lazy<MongoStatus> MongoManager::CoPing()
{
    async_simple::Promise<MongoStatus> promise;
    auto future = promise.getFuture();
    AsyncPing([promise = std::move(promise)](MongoStatus status) mutable {
        promise.setValue(std::move(status));
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<std::pair<MongoStatus, bool>> MongoManager::CoInsertOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value doc)
{
    return CoCall<bool>([this, db, coll, doc = std::move(doc)](auto cb) mutable {
        AsyncInsertOne(db, coll, std::move(doc), std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoFindOne(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter, MongoFindOptions opts)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), opts = std::move(opts)](auto cb) mutable {
            AsyncFindOne(db, coll, std::move(filter), std::move(opts), std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
MongoManager::CoFind(const std::string& db, const std::string& coll,
                     bsoncxx::document::value filter, MongoFindOptions opts)
{
    return CoCall<std::vector<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), opts = std::move(opts)](auto cb) mutable {
            AsyncFind(db, coll, std::move(filter), std::move(opts), std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>> MongoManager::CoCount(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    return CoCall<int64_t>([this, db, coll, filter = std::move(filter)](auto cb) mutable {
        AsyncCount(db, coll, std::move(filter), std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>> MongoManager::CoUpdateOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update, bool upsert)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), update = std::move(update), upsert](
            auto cb) mutable {
            AsyncUpdateOne(db, coll, std::move(filter), std::move(update), upsert, std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>> MongoManager::CoDeleteOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    return CoCall<int64_t>([this, db, coll, filter = std::move(filter)](auto cb) mutable {
        AsyncDeleteOne(db, coll, std::move(filter), std::move(cb));
    });
}

} // namespace gb

// ── 受控关闭入口 ──────────────────────────────────────────────────────────

void CloseMongo()
{
    gb::MongoManager::Instance()->Shutdown();
}
