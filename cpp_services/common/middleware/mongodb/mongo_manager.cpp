module;
#include <exception>
#include <source_location>
#include <asio/thread_pool.hpp>
#include <asio/post.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/exception/exception.hpp>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <mongocxx/bulk_write.hpp>
#include <mongocxx/options/replace.hpp>
#include <mongocxx/client.hpp>
#include <mongocxx/collection.hpp>
#include <mongocxx/database.hpp>
#include <mongocxx/exception/exception.hpp>
#include <mongocxx/instance.hpp>
#include <mongocxx/model/delete_many.hpp>
#include <mongocxx/model/delete_one.hpp>
#include <mongocxx/model/insert_one.hpp>
#include <mongocxx/model/replace_one.hpp>
#include <mongocxx/model/update_many.hpp>
#include <mongocxx/model/update_one.hpp>
#include <mongocxx/model/write.hpp>
#include <mongocxx/options/aggregate.hpp>
#include <mongocxx/options/bulk_write.hpp>
#include <mongocxx/options/find.hpp>
#include <mongocxx/options/find_one_and_delete.hpp>
#include <mongocxx/options/find_one_and_replace.hpp>
#include <mongocxx/options/find_one_and_update.hpp>
#include <mongocxx/options/index.hpp>
#include <mongocxx/options/insert.hpp>
#include <mongocxx/options/update.hpp>
#include <mongocxx/pipeline.hpp>
#include <mongocxx/pool.hpp>
#include <mongocxx/result/bulk_write.hpp>
#include <mongocxx/uri.hpp>
#include <atomic>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/Future.h>
#include <async_simple/coro/Lazy.h>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
module gb.middleware.mongodb;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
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

/// 把插入结果的 _id（bson_value）转成可读文本：ObjectId→24 hex，字符串/数值→文本。
std::string IdValueToString(const bsoncxx::types::bson_value::view& v)
{
    switch (v.type())
    {
    case bsoncxx::type::k_oid:    return v.get_oid().value.to_string();
    case bsoncxx::type::k_string: return std::string(v.get_string().value);
    case bsoncxx::type::k_int32:  return std::to_string(v.get_int32().value);
    case bsoncxx::type::k_int64:  return std::to_string(v.get_int64().value);
    case bsoncxx::type::k_double: return std::to_string(v.get_double().value);
    default:                      return {};
    }
}

MongoInsertManyResult BuildInsertManyResult(const mongocxx::result::insert_many& r)
{
    MongoInsertManyResult out;
    out.inserted = r.inserted_count();
    const auto ids = r.inserted_ids();
    out.ids.reserve(ids.size());
    for (const auto& kv : ids)
        out.ids.push_back(IdValueToString(kv.second.get_value()));
    return out;
}

/// 构造 createIndex 的索引选项文档（name/unique/sparse）。
bsoncxx::document::value BuildIndexOptions(const MongoIndexSpec& spec)
{
    using namespace bsoncxx::builder::basic;
    document doc;
    if (!spec.name.empty())
        doc.append(kvp("name", spec.name));
    if (spec.unique)
        doc.append(kvp("unique", true));
    if (spec.sparse)
        doc.append(kvp("sparse", true));
    return doc.extract();
}

mongocxx::pipeline MakePipeline(const bsoncxx::array::view& stages)
{
    mongocxx::pipeline p;
    p.append_stages(stages);
    return p;
}

/// 校验批量写操作列表（空列表、缺失必需字段）
bool ValidateBulkOps(const std::vector<MongoBulkOp>& ops, std::string& err)
{
    if (ops.empty())
    {
        err = "operations must not be empty";
        return false;
    }
    for (size_t i = 0; i < ops.size(); ++i)
    {
        const MongoBulkOp& op = ops[i];
        const std::string  at = "operations[" + std::to_string(i) + "]";
        switch (op.kind)
        {
        case MongoBulkOpKind::InsertOne:
            if (!op.doc)
            {
                err = at + ": insertOne requires doc";
                return false;
            }
            break;
        case MongoBulkOpKind::UpdateOne:
        case MongoBulkOpKind::UpdateMany:
            if (!op.filter)
            {
                err = at + ": update requires filter";
                return false;
            }
            if (!op.update && !op.pipeline)
            {
                err = at + ": update requires update or pipeline";
                return false;
            }
            break;
        case MongoBulkOpKind::ReplaceOne:
            if (!op.filter || !op.doc)
            {
                err = at + ": replaceOne requires filter and doc";
                return false;
            }
            break;
        case MongoBulkOpKind::DeleteOne:
        case MongoBulkOpKind::DeleteMany:
            if (!op.filter)
            {
                err = at + ": delete requires filter";
                return false;
            }
            break;
        }
    }
    return true;
}

/// 按 MongoBulkOp 构造驱动批量写模型（模型持有 op 内 BSON 的 view，调用方保证 ops 存活）。
bool BuildBulkWrites(const std::vector<MongoBulkOp>& ops,
                     std::vector<mongocxx::model::write>& out, std::string& err)
{
    if (!ValidateBulkOps(ops, err))
        return false;
    out.reserve(ops.size());
    for (const auto& op : ops)
    {
        switch (op.kind)
        {
        case MongoBulkOpKind::InsertOne:
            out.emplace_back(mongocxx::model::insert_one(op.doc->view()));
            break;
        case MongoBulkOpKind::UpdateOne:
        case MongoBulkOpKind::UpdateMany:
        {
            const bool one = op.kind == MongoBulkOpKind::UpdateOne;
            if (op.pipeline)
            {
                mongocxx::pipeline p = MakePipeline(op.pipeline->view());
                if (one)
                {
                    mongocxx::model::update_one u(op.filter->view(), p);
                    if (op.upsert)
                        u.upsert(true);
                    out.emplace_back(std::move(u));
                }
                else
                {
                    mongocxx::model::update_many u(op.filter->view(), p);
                    if (op.upsert)
                        u.upsert(true);
                    out.emplace_back(std::move(u));
                }
            }
            else if (one)
            {
                mongocxx::model::update_one u(op.filter->view(), op.update->view());
                if (op.upsert)
                    u.upsert(true);
                out.emplace_back(std::move(u));
            }
            else
            {
                mongocxx::model::update_many u(op.filter->view(), op.update->view());
                if (op.upsert)
                    u.upsert(true);
                out.emplace_back(std::move(u));
            }
            break;
        }
        case MongoBulkOpKind::ReplaceOne:
        {
            mongocxx::model::replace_one r(op.filter->view(), op.doc->view());
            if (op.upsert)
                r.upsert(true);
            out.emplace_back(std::move(r));
            break;
        }
        case MongoBulkOpKind::DeleteOne:
            out.emplace_back(mongocxx::model::delete_one(op.filter->view()));
            break;
        case MongoBulkOpKind::DeleteMany:
            out.emplace_back(mongocxx::model::delete_many(op.filter->view()));
            break;
        }
    }
    return true;
}

MongoBulkResult ToBulkResult(const mongocxx::result::bulk_write& r)
{
    MongoBulkResult out;
    out.inserted = r.inserted_count();
    out.matched  = r.matched_count();
    out.modified = r.modified_count();
    out.deleted  = r.deleted_count();
    out.upserted = r.upserted_count();
    return out;
}

/// 执行批量写（ops 必须在本次调用期间存活；供 Async op 线程与 Sync 复用）。
MongoBulkResult ExecuteBulkWrite(mongocxx::collection& collection,
                                 const std::vector<MongoBulkOp>& ops, bool ordered,
                                 std::string& build_err)
{
    MongoBulkResult out;
    std::vector<mongocxx::model::write> writes;
    if (!BuildBulkWrites(ops, writes, build_err))
        return out;
    mongocxx::options::bulk_write bo;
    bo.ordered(ordered);
    auto bw = collection.create_bulk_write(bo);
    for (const auto& w : writes)
        bw.append(w);
    auto res = bw.execute();
    if (res.has_value())
        out = ToBulkResult(*res);
    return out;
}

void ApplyModifyOptions(mongocxx::options::find_one_and_update& o,
                        const MongoFindOneAndModifyOptions& opts)
{
    if (opts.return_after)
        o.return_document(mongocxx::options::return_document::k_after);
    if (opts.upsert)
        o.upsert(true);
    if (opts.sort)
        o.sort(opts.sort->view());
    if (opts.projection)
        o.projection(opts.projection->view());
}

void ApplyModifyOptions(mongocxx::options::find_one_and_replace& o,
                        const MongoFindOneAndModifyOptions& opts)
{
    if (opts.return_after)
        o.return_document(mongocxx::options::return_document::k_after);
    if (opts.upsert)
        o.upsert(true);
    if (opts.sort)
        o.sort(opts.sort->view());
    if (opts.projection)
        o.projection(opts.projection->view());
}

void ApplyModifyOptions(mongocxx::options::find_one_and_delete& o,
                        const MongoFindOneAndModifyOptions& opts)
{
    if (opts.sort)
        o.sort(opts.sort->view());
    if (opts.projection)
        o.projection(opts.projection->view());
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
async_simple::coro::Lazy<std::pair<MongoStatus, T>> CoCall(Start start)
{
    using Result = std::pair<MongoStatus, T>;
    co_return co_await gb::CallbackAwaiter<Result>(
        [start = std::move(start)](std::function<void(Result)> done) mutable {
            start([done = std::move(done)](MongoStatus status, T value) mutable {
                done(Result{std::move(status), std::move(value)});
            });
        });
}

template <typename Start>
async_simple::coro::Lazy<MongoStatus> CoCallStatus(Start start)
{
    co_return co_await gb::CallbackAwaiter<MongoStatus>(
        [start = std::move(start)](std::function<void(MongoStatus)> done) mutable {
            start([done = std::move(done)](MongoStatus status) mutable {
                done(std::move(status));
            });
        });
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
        gb::log::Info(std::source_location::current(), "MongoManager initialized: host={} port={} pool_size={} op_threads={}",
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

void MongoManager::AsyncInsertMany(const std::string& db, const std::string& coll,
                                   std::vector<bsoncxx::document::value> docs, bool ordered,
                                   InsertManyCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    if (docs.empty())
    {
        cb(MakeInvalid("documents must not be empty"), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, docs = std::move(docs), ordered,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoInsertManyResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                std::vector<bsoncxx::document::view> views;
                views.reserve(docs.size());
                for (const auto& doc : docs)
                    views.push_back(doc.view());
                mongocxx::options::insert io;
                io.ordered(ordered);
                auto res = collection.insert_many(views.begin(), views.end(), io);
                if (res.has_value())
                    out = BuildInsertManyResult(*res);
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status), std::move(out));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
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

void MongoManager::AsyncAggregate(const std::string& db, const std::string& coll,
                                  bsoncxx::array::value pipeline,
                                  MongoAggregateOptions opts, DocsCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, pipeline = std::move(pipeline), opts,
         cb](std::shared_ptr<PoolState> st) mutable {
            std::vector<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::aggregate ao;
                if (opts.allow_disk_use)
                    ao.allow_disk_use(true);
                if (opts.batch_size > 0)
                    ao.batch_size(opts.batch_size);
                auto cursor = collection.aggregate(MakePipeline(pipeline.view()), ao);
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

void MongoManager::AsyncUpdateOnePipeline(const std::string& db, const std::string& coll,
                                          bsoncxx::document::value filter,
                                          bsoncxx::array::value pipeline, bool upsert,
                                          UpdateCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), pipeline = std::move(pipeline), upsert,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoUpdateResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::update uo;
                if (upsert)
                    uo.upsert(true);
                auto res = collection.update_one(filter.view(),
                                                 MakePipeline(pipeline.view()), uo);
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

void MongoManager::AsyncUpdateManyPipeline(const std::string& db, const std::string& coll,
                                           bsoncxx::document::value filter,
                                           bsoncxx::array::value pipeline, bool upsert,
                                           UpdateCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), pipeline = std::move(pipeline), upsert,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoUpdateResult out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::update uo;
                if (upsert)
                    uo.upsert(true);
                auto res = collection.update_many(filter.view(),
                                                  MakePipeline(pipeline.view()), uo);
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

void MongoManager::AsyncCreateIndex(const std::string& db, const std::string& coll,
                                    MongoIndexSpec spec, StatusCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr));
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, spec = std::move(spec), cb](std::shared_ptr<PoolState> st) mutable {
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto options    = BuildIndexOptions(spec);
                (void)collection.create_index(spec.keys.view(), options.view());
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc));
}

void MongoManager::AsyncCreateIndexes(const std::string& db, const std::string& coll,
                                      std::vector<MongoIndexSpec> specs, StatusCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr));
        return;
    }
    if (specs.empty())
    {
        cb(MakeInvalid("indexes must not be empty"));
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, specs = std::move(specs),
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                for (const auto& spec : specs)
                {
                    auto options = BuildIndexOptions(spec);
                    (void)collection.create_index(spec.keys.view(), options.view());
                }
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc));
}

void MongoManager::AsyncDropIndex(const std::string& db, const std::string& coll,
                                  const std::string& name, StatusCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr));
        return;
    }
    if (name.empty())
    {
        cb(MakeInvalid("index name is empty"));
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, name, cb](std::shared_ptr<PoolState> st) mutable {
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                collection.indexes().drop_one(name);
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc));
}

void MongoManager::AsyncListIndexes(const std::string& db, const std::string& coll, DocsCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, cb](std::shared_ptr<PoolState> st) mutable {
            std::vector<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                auto cursor     = collection.list_indexes();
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

void MongoManager::AsyncDropCollection(const std::string& db, const std::string& coll,
                                       StatusCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr));
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, cb](std::shared_ptr<PoolState> st) mutable {
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                collection.drop();
            });
            if (!status.ok())
                d.metrics.OnOpError();
            cb(std::move(status));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc));
}

void MongoManager::AsyncBulkWrite(const std::string& db, const std::string& coll,
                                  std::vector<MongoBulkOp> ops, bool ordered,
                                  BulkWriteCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr) || !ValidateBulkOps(ops, verr))
    {
        cb(MakeInvalid(verr), {});
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, ops = std::move(ops), ordered,
         cb](std::shared_ptr<PoolState> st) mutable {
            MongoBulkResult out;
            std::string berr;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                out = ExecuteBulkWrite(collection, ops, ordered, berr);
            });
            if (!status.ok())
            {
                d.metrics.OnOpError();
            }
            else if (!berr.empty())
            {
                status = MakeInvalid(berr);
                d.metrics.OnOpError();
            }
            cb(std::move(status), std::move(out));
        });
    if (rc != MongoError::Ok)
        cb(MakeError(rc), {});
}

void MongoManager::AsyncFindOneAndUpdate(const std::string& db, const std::string& coll,
                                         bsoncxx::document::value filter,
                                         bsoncxx::document::value update,
                                         MongoFindOneAndModifyOptions opts, DocCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), std::nullopt);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), update = std::move(update),
         opts = std::move(opts), cb](std::shared_ptr<PoolState> st) mutable {
            std::optional<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::find_one_and_update o;
                ApplyModifyOptions(o, opts);
                auto res = collection.find_one_and_update(filter.view(), update.view(), o);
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

void MongoManager::AsyncFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                                                 bsoncxx::document::value filter,
                                                 bsoncxx::array::value pipeline,
                                                 MongoFindOneAndModifyOptions opts, DocCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), std::nullopt);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), pipeline = std::move(pipeline),
         opts = std::move(opts), cb](std::shared_ptr<PoolState> st) mutable {
            std::optional<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::find_one_and_update o;
                ApplyModifyOptions(o, opts);
                auto res = collection.find_one_and_update(filter.view(),
                                                          MakePipeline(pipeline.view()), o);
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

void MongoManager::AsyncFindOneAndReplace(const std::string& db, const std::string& coll,
                                          bsoncxx::document::value filter,
                                          bsoncxx::document::value replacement,
                                          MongoFindOneAndModifyOptions opts, DocCb cb)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
    {
        cb(MakeInvalid(verr), std::nullopt);
        return;
    }
    auto& d = *impl_;
    const int rc = d.Enqueue(
        [&d, db, coll, filter = std::move(filter), replacement = std::move(replacement),
         opts = std::move(opts), cb](std::shared_ptr<PoolState> st) mutable {
            std::optional<bsoncxx::document::value> out;
            MongoStatus status = Impl::WithClient(*st, [&](mongocxx::client& client) {
                auto collection = client[db][coll];
                mongocxx::options::find_one_and_replace o;
                ApplyModifyOptions(o, opts);
                auto res = collection.find_one_and_replace(filter.view(), replacement.view(), o);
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

void MongoManager::AsyncFindOneAndDelete(const std::string& db, const std::string& coll,
                                         bsoncxx::document::value filter,
                                         MongoFindOneAndModifyOptions opts, DocCb cb)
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
                mongocxx::options::find_one_and_delete o;
                ApplyModifyOptions(o, opts);
                auto res = collection.find_one_and_delete(filter.view(), o);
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

std::pair<MongoStatus, MongoInsertManyResult> MongoManager::SyncInsertMany(
    const std::string& db, const std::string& coll,
    std::vector<bsoncxx::document::value> docs, bool ordered)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    if (docs.empty())
        return {MakeInvalid("documents must not be empty"), {}};
    MongoInsertManyResult out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        std::vector<bsoncxx::document::view> views;
        views.reserve(docs.size());
        for (const auto& doc : docs)
            views.push_back(doc.view());
        mongocxx::options::insert io;
        io.ordered(ordered);
        auto res = collection.insert_many(views.begin(), views.end(), io);
        if (res.has_value())
            out = BuildInsertManyResult(*res);
    });
    return {std::move(status), std::move(out)};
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

std::pair<MongoStatus, std::vector<bsoncxx::document::value>> MongoManager::SyncAggregate(
    const std::string& db, const std::string& coll, bsoncxx::array::value pipeline,
    MongoAggregateOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    std::vector<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::aggregate ao;
        if (opts.allow_disk_use)
            ao.allow_disk_use(true);
        if (opts.batch_size > 0)
            ao.batch_size(opts.batch_size);
        auto cursor = collection.aggregate(MakePipeline(pipeline.view()), ao);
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

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncUpdateOnePipeline(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::array::value pipeline, bool upsert)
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
        auto res = collection.update_one(filter.view(), MakePipeline(pipeline.view()), uo);
        if (res.has_value())
        {
            out.matched  = res->matched_count();
            out.modified = res->modified_count();
            out.upserted = res->upserted_id().has_value();
        }
    });
    return {std::move(status), out};
}

std::pair<MongoStatus, MongoUpdateResult> MongoManager::SyncUpdateManyPipeline(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::array::value pipeline, bool upsert)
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
        auto res = collection.update_many(filter.view(), MakePipeline(pipeline.view()), uo);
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

MongoStatus MongoManager::SyncCreateIndex(const std::string& db, const std::string& coll,
                                          MongoIndexSpec spec)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return MakeInvalid(verr);
    return impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto options    = BuildIndexOptions(spec);
        (void)collection.create_index(spec.keys.view(), options.view());
    });
}

MongoStatus MongoManager::SyncCreateIndexes(const std::string& db, const std::string& coll,
                                            std::vector<MongoIndexSpec> specs)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return MakeInvalid(verr);
    if (specs.empty())
        return MakeInvalid("indexes must not be empty");
    return impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        for (const auto& spec : specs)
        {
            auto options = BuildIndexOptions(spec);
            (void)collection.create_index(spec.keys.view(), options.view());
        }
    });
}

MongoStatus MongoManager::SyncDropIndex(const std::string& db, const std::string& coll,
                                        const std::string& name)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return MakeInvalid(verr);
    if (name.empty())
        return MakeInvalid("index name is empty");
    return impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        collection.indexes().drop_one(name);
    });
}

std::pair<MongoStatus, std::vector<bsoncxx::document::value>> MongoManager::SyncListIndexes(
    const std::string& db, const std::string& coll)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), {}};
    std::vector<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        auto cursor     = collection.list_indexes();
        for (const auto& doc : cursor)
            out.emplace_back(doc);
    });
    return {std::move(status), std::move(out)};
}

MongoStatus MongoManager::SyncDropCollection(const std::string& db, const std::string& coll)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return MakeInvalid(verr);
    return impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        collection.drop();
    });
}

std::pair<MongoStatus, MongoBulkResult> MongoManager::SyncBulkWrite(
    const std::string& db, const std::string& coll, std::vector<MongoBulkOp> ops, bool ordered)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr) || !ValidateBulkOps(ops, verr))
        return {MakeInvalid(verr), {}};
    MongoBulkResult out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        std::string berr;
        MongoBulkResult res = ExecuteBulkWrite(collection, ops, ordered, berr);
        if (!berr.empty())
            throw std::runtime_error(berr);
        out = res;
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>> MongoManager::SyncFindOneAndUpdate(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update, MongoFindOneAndModifyOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::find_one_and_update o;
        ApplyModifyOptions(o, opts);
        auto res = collection.find_one_and_update(filter.view(), update.view(), o);
        if (res.has_value())
            out = std::move(*res);
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
MongoManager::SyncFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                                           bsoncxx::document::value filter,
                                           bsoncxx::array::value pipeline,
                                           MongoFindOneAndModifyOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::find_one_and_update o;
        ApplyModifyOptions(o, opts);
        auto res = collection.find_one_and_update(filter.view(), MakePipeline(pipeline.view()), o);
        if (res.has_value())
            out = std::move(*res);
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
MongoManager::SyncFindOneAndReplace(const std::string& db, const std::string& coll,
                                    bsoncxx::document::value filter,
                                    bsoncxx::document::value replacement,
                                    MongoFindOneAndModifyOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::find_one_and_replace o;
        ApplyModifyOptions(o, opts);
        auto res = collection.find_one_and_replace(filter.view(), replacement.view(), o);
        if (res.has_value())
            out = std::move(*res);
    });
    return {std::move(status), std::move(out)};
}

std::pair<MongoStatus, std::optional<bsoncxx::document::value>> MongoManager::SyncFindOneAndDelete(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    MongoFindOneAndModifyOptions opts)
{
    std::string verr;
    if (!ValidateTarget(db, coll, verr))
        return {MakeInvalid(verr), std::nullopt};
    std::optional<bsoncxx::document::value> out;
    MongoStatus status = impl_->RunSync([&](mongocxx::client& client) {
        auto collection = client[db][coll];
        mongocxx::options::find_one_and_delete o;
        ApplyModifyOptions(o, opts);
        auto res = collection.find_one_and_delete(filter.view(), o);
        if (res.has_value())
            out = std::move(*res);
    });
    return {std::move(status), std::move(out)};
}

// ── C++ 协程接口 ──────────────────────────────────────────────────────────

async_simple::coro::Lazy<MongoStatus> MongoManager::CoPing()
{
    co_return co_await gb::CallbackAwaiter<MongoStatus>(
        [this](std::function<void(MongoStatus)> done) mutable {
            AsyncPing([done = std::move(done)](MongoStatus status) mutable {
                done(std::move(status));
            });
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, bool>> MongoManager::CoInsertOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value doc)
{
    return CoCall<bool>([this, db, coll, doc = std::move(doc)](auto cb) mutable {
        AsyncInsertOne(db, coll, std::move(doc), std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoInsertManyResult>>
MongoManager::CoInsertMany(const std::string& db, const std::string& coll,
                           std::vector<bsoncxx::document::value> docs, bool ordered)
{
    return CoCall<MongoInsertManyResult>(
        [this, db, coll, docs = std::move(docs), ordered](auto cb) mutable {
            AsyncInsertMany(db, coll, std::move(docs), ordered, std::move(cb));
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

async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
MongoManager::CoAggregate(const std::string& db, const std::string& coll,
                          bsoncxx::array::value pipeline, MongoAggregateOptions opts)
{
    return CoCall<std::vector<bsoncxx::document::value>>(
        [this, db, coll, pipeline = std::move(pipeline), opts](auto cb) mutable {
            AsyncAggregate(db, coll, std::move(pipeline), opts, std::move(cb));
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

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>> MongoManager::CoUpdateMany(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update, bool upsert)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), update = std::move(update), upsert](
            auto cb) mutable {
            AsyncUpdateMany(db, coll, std::move(filter), std::move(update), upsert, std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
MongoManager::CoUpdateOnePipeline(const std::string& db, const std::string& coll,
                                  bsoncxx::document::value filter,
                                  bsoncxx::array::value pipeline, bool upsert)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), pipeline = std::move(pipeline),
         upsert](auto cb) mutable {
            AsyncUpdateOnePipeline(db, coll, std::move(filter), std::move(pipeline), upsert,
                                   std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
MongoManager::CoUpdateManyPipeline(const std::string& db, const std::string& coll,
                                   bsoncxx::document::value filter,
                                   bsoncxx::array::value pipeline, bool upsert)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), pipeline = std::move(pipeline),
         upsert](auto cb) mutable {
            AsyncUpdateManyPipeline(db, coll, std::move(filter), std::move(pipeline), upsert,
                                    std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>> MongoManager::CoReplaceOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value replacement, bool upsert)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), replacement = std::move(replacement),
         upsert](auto cb) mutable {
            AsyncReplaceOne(db, coll, std::move(filter), std::move(replacement), upsert,
                            std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>> MongoManager::CoUpsert(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter,
    bsoncxx::document::value update)
{
    return CoCall<MongoUpdateResult>(
        [this, db, coll, filter = std::move(filter), update = std::move(update)](
            auto cb) mutable {
            AsyncUpsert(db, coll, std::move(filter), std::move(update), std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>> MongoManager::CoDeleteOne(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    return CoCall<int64_t>([this, db, coll, filter = std::move(filter)](auto cb) mutable {
        AsyncDeleteOne(db, coll, std::move(filter), std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>> MongoManager::CoDeleteMany(
    const std::string& db, const std::string& coll, bsoncxx::document::value filter)
{
    return CoCall<int64_t>([this, db, coll, filter = std::move(filter)](auto cb) mutable {
        AsyncDeleteMany(db, coll, std::move(filter), std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoRunCommand(const std::string& db, bsoncxx::document::value command)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, command = std::move(command)](auto cb) mutable {
            AsyncRunCommand(db, std::move(command), std::move(cb));
        });
}

async_simple::coro::Lazy<MongoStatus> MongoManager::CoCreateIndex(const std::string& db,
                                                                   const std::string& coll,
                                                                   MongoIndexSpec spec)
{
    return CoCallStatus([this, db, coll, spec = std::move(spec)](auto cb) mutable {
        AsyncCreateIndex(db, coll, std::move(spec), std::move(cb));
    });
}

async_simple::coro::Lazy<MongoStatus> MongoManager::CoCreateIndexes(
    const std::string& db, const std::string& coll, std::vector<MongoIndexSpec> specs)
{
    return CoCallStatus([this, db, coll, specs = std::move(specs)](auto cb) mutable {
        AsyncCreateIndexes(db, coll, std::move(specs), std::move(cb));
    });
}

async_simple::coro::Lazy<MongoStatus> MongoManager::CoDropIndex(const std::string& db,
                                                                 const std::string& coll,
                                                                 const std::string& name)
{
    return CoCallStatus([this, db, coll, name](auto cb) mutable {
        AsyncDropIndex(db, coll, name, std::move(cb));
    });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
MongoManager::CoListIndexes(const std::string& db, const std::string& coll)
{
    return CoCall<std::vector<bsoncxx::document::value>>(
        [this, db, coll](auto cb) mutable { AsyncListIndexes(db, coll, std::move(cb)); });
}

async_simple::coro::Lazy<MongoStatus> MongoManager::CoDropCollection(const std::string& db,
                                                                      const std::string& coll)
{
    return CoCallStatus(
        [this, db, coll](auto cb) mutable { AsyncDropCollection(db, coll, std::move(cb)); });
}

async_simple::coro::Lazy<std::pair<MongoStatus, MongoBulkResult>> MongoManager::CoBulkWrite(
    const std::string& db, const std::string& coll, std::vector<MongoBulkOp> ops, bool ordered)
{
    return CoCall<MongoBulkResult>(
        [this, db, coll, ops = std::move(ops), ordered](auto cb) mutable {
            AsyncBulkWrite(db, coll, std::move(ops), ordered, std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoFindOneAndUpdate(const std::string& db, const std::string& coll,
                                 bsoncxx::document::value filter, bsoncxx::document::value update,
                                 MongoFindOneAndModifyOptions opts)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), update = std::move(update),
         opts = std::move(opts)](auto cb) mutable {
            AsyncFindOneAndUpdate(db, coll, std::move(filter), std::move(update), std::move(opts),
                                  std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                                         bsoncxx::document::value filter,
                                         bsoncxx::array::value pipeline,
                                         MongoFindOneAndModifyOptions opts)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), pipeline = std::move(pipeline),
         opts = std::move(opts)](auto cb) mutable {
            AsyncFindOneAndUpdatePipeline(db, coll, std::move(filter), std::move(pipeline),
                                          std::move(opts), std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoFindOneAndReplace(const std::string& db, const std::string& coll,
                                  bsoncxx::document::value filter,
                                  bsoncxx::document::value replacement,
                                  MongoFindOneAndModifyOptions opts)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), replacement = std::move(replacement),
         opts = std::move(opts)](auto cb) mutable {
            AsyncFindOneAndReplace(db, coll, std::move(filter), std::move(replacement),
                                   std::move(opts), std::move(cb));
        });
}

async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
MongoManager::CoFindOneAndDelete(const std::string& db, const std::string& coll,
                                 bsoncxx::document::value filter,
                                 MongoFindOneAndModifyOptions opts)
{
    return CoCall<std::optional<bsoncxx::document::value>>(
        [this, db, coll, filter = std::move(filter), opts = std::move(opts)](auto cb) mutable {
            AsyncFindOneAndDelete(db, coll, std::move(filter), std::move(opts), std::move(cb));
        });
}

} // namespace gb

// ── 受控关闭入口 ──────────────────────────────────────────────────────────

void CloseMongo()
{
    gb::MongoManager::Instance()->Shutdown();
}
