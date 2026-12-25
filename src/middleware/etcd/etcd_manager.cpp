#include "middleware/etcd/etcd_manager.h"

#include "log/log.h"
#include "observability/metrics.h"

#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>

#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>

#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

NAMESPACE_BEGIN(gb)

namespace
{
// ────────────────────────────────────────────────────────────────────────
// EtcdPoolAwaiter —— 在 EtcdManager 自有线程池上执行阻塞调用，
// 完成后回投到发起调用的 Worker 线程（协程恢复）。
// 与 ThreadPoolAwaiter 语义一致，但绝不使用全局 ThreadPoolScheduler
// （游戏业务重型计算专用，中间件禁用）。
// ────────────────────────────────────────────────────────────────────────

/// Etcd 协程等待的共享状态。
/// 原子双重校验模式：提交任务后先记录 suspend 状态，线程池完成时
/// 若已 suspend 则回投恢复，若尚未 suspend 则标记完成，
/// 由 await_suspend 检查后决定是否挂起。
template <typename T>
class EtcdPoolAwaitState
{
public:
    using TaskFunc = std::function<T()>;

    explicit EtcdPoolAwaitState(TaskFunc task) :
        task_(std::move(task))
    {
    }

    void Bind(std::coroutine_handle<> handle, WorkerPtr worker)
    {
        handle_ = handle;
        worker_ = std::move(worker);
    }

    /// 在 EtcdManager 自有线程池上执行，执行完后回投到发起 Worker。
    void ExecuteOnPool()
    {
        if constexpr (std::is_void_v<T>)
        {
            task_();
        }
        else
        {
            try
            {
                result_.emplace(task_());
            }
            catch (...)
            {
                exception_ = std::current_exception();
            }
        }
        NotifyCompleted();
    }

    /// 在 await_suspend 中调用。返回 true 表示协程需要挂起，
    /// false 表示任务已经完成不需要挂起。
    bool FinishSuspend()
    {
        suspend_finished_.store(true, std::memory_order_release);
        return !completed_.load(std::memory_order_acquire);
    }

    T TakeResult()
    {
        if (exception_)
            std::rethrow_exception(exception_);
        if constexpr (!std::is_void_v<T>)
        {
            return std::move(*result_);
        }
    }

private:
    void NotifyCompleted()
    {
        if (completed_.exchange(true, std::memory_order_acq_rel))
            return; // 已处理过

        if (suspend_finished_.load(std::memory_order_acquire))
        {
            auto h = handle_;
            auto w = std::move(worker_);
            w->Post([h]() { h.resume(); });
        }
        // 否则: FinishSuspend() 中的 completed_ 检查会发现并返回 false
    }

private:
    TaskFunc                     task_;
    std::optional<T>             result_{};
    std::exception_ptr           exception_{};
    std::coroutine_handle<>      handle_{};
    WorkerPtr                    worker_;
    std::atomic<bool>            suspend_finished_{false};
    std::atomic<bool>            completed_{false};
};

/// Etcd 协程可等待对象。
/// 用法：co_await EtcdPoolAwaiter<T>(op_pool_, lambda)
template <typename T>
struct EtcdPoolAwaiter
{
    using state_type = EtcdPoolAwaitState<T>;

    explicit EtcdPoolAwaiter(Asio::thread_pool& pool, typename state_type::TaskFunc task) :
        pool_(pool),
        state_(std::make_shared<state_type>(std::move(task)))
    {
    }

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        auto worker = WorkerManager::Instance()->GetCurWorker();
        if (!worker)
        {
            LOG_WARN("EtcdPoolAwaiter used outside of Worker thread, running inline");
            state_->Bind(handle, WorkerPtr{});
            state_->ExecuteOnPool();
            return false;
        }
        state_->Bind(handle, worker);
        Asio::post(pool_, [state = state_]() { state->ExecuteOnPool(); });
        return state_->FinishSuspend();
    }

    T await_resume() { return state_->TakeResult(); }

private:
    Asio::thread_pool&           pool_;
    std::shared_ptr<state_type>  state_;
};
}

// ────────────────────────────────────────────────────────────────────────
// 私有工具
// ────────────────────────────────────────────────────────────────────────

EtcdManager::SyncClientPtr EtcdManager::GetClient()
{
    std::lock_guard<std::mutex> lock(client_mutex_);
    return client_;
}

/// 在 EtcdManager 自有线程池（op_pool_，单线程）上执行阻塞调用。
/// op_pool_ 单线程天然串行访问 SyncClient（etcd-cpp-apiv3 未声明并发安全），
/// 无需互斥锁。连接不可用（client 为 null）时快速失败。
async_simple::coro::Lazy<etcd::Response> EtcdManager::RunOp(SyncClientPtr client,
                                                            RawOpFn op)
{
    if (!client)
    {
        LOG_WARN("[EtcdManager] operation while disconnected");
        throw std::runtime_error("etcd disconnected");
    }
    // 在 EtcdManager 自有线程池执行后自动回投到发起 Worker 线程。
    // 不使用全局 ThreadPoolScheduler —— 那是游戏业务重型计算专用资源。
    co_return co_await EtcdPoolAwaiter<etcd::Response>(
        op_pool_,
        [client, op]() -> etcd::Response {
            return op(*client);
        });
}

/// 库错误码 → EtcdError 码。
int EtcdManager::MapError(int code)
{
    switch (code)
    {
    case 0:                                 return EtcdError::OK;
    case 5:                                 return EtcdError::KeyNotFound;   // gRPC NOT_FOUND 错误码
    case EtcdError::KeyNotFound:            return EtcdError::KeyNotFound;
    case EtcdError::CompareFailed:          return EtcdError::CompareFailed;
    case EtcdError::KeyAlreadyExists:       return EtcdError::KeyAlreadyExists;
    case EtcdError::Cancelled:              return EtcdError::Cancelled;
    case 600:                               return EtcdError::RequestFailed; // 库内网络异常
    default:                                return EtcdError::RequestFailed;
    }
}

/// 通用包装：在 EtcdManager 自有线程池上执行 op，成功则 convert(resp)，失败/异常映射错误码。
/// 返回 Lazy<EtcdResult<T>>，在发起 Worker 线程继续。
template<typename T>
async_simple::coro::Lazy<EtcdResult<T>> EtcdManager::RunOpResult(
    SyncClientPtr client,
    RawOpFn op,
    std::function<EtcdResult<T>(const etcd::Response&)> convert)
{
    try
    {
        auto resp = co_await RunOp(client, op);
        if (resp.is_ok())
            co_return convert(resp);
        co_return EtcdResult<T>{MapError(resp.error_code())};
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("[EtcdManager] op exception: {}", e.what());
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
    catch (...)
    {
        LOG_ERROR("[EtcdManager] op non-std exception escaped");
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
}

// ────────────────────────────────────────────────────────────────────────
// 连接管理
// ────────────────────────────────────────────────────────────────────────

int EtcdManager::Connect(const std::string& url)
{
    if (url.empty())
    {
        LOG_ERROR("[EtcdManager] Connect: empty url");
        return -1;
    }

    // 幂等：已连接到同一 url 则直接返回，不重建连接。
    // 多 Worker 各自 InitLua 时都会调用 Connect；若每次都断开重建，
    // 后到的 Connect 会拆掉先到的连接，打断在途 gRPC 请求（写已送达但响应丢失）。
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (client_ && connected_.load(std::memory_order_relaxed) && connected_url_ == url)
            return 0;
    }

    // 已连接到其他 url 则先完整断开（取消 Watch/KeepAlive），避免旧连接残留
    if (connected_.load(std::memory_order_acquire))
        Disconnect();

    std::lock_guard<std::mutex> lock(client_mutex_);
    try
    {
        auto client = std::make_shared<etcd::SyncClient>(url);
        client_         = client;
        connected_url_  = url;
        connected_.store(true, std::memory_order_release);
        gb::metrics::Registry::Instance().SetGauge("gb_etcd_connected", 1);
        LOG_INFO("[EtcdManager] connected to {}", url);
        return 0;
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("[EtcdManager] Connect failed: {}", e.what());
        client_.reset();
        connected_url_.clear();
        connected_.store(false, std::memory_order_release);
        auto& reg = gb::metrics::Registry::Instance();
        reg.SetGauge("gb_etcd_connected", 0);
        reg.Inc("gb_etcd_connect_failures_total");
        return -1;
    }
}

void EtcdManager::Disconnect()
{
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (!client_)
            return;
    }

    // 1. 取消全部 Watch（join 内部线程）
    {
        std::vector<std::shared_ptr<WatchCtx>> ctxs;
        {
            std::lock_guard<std::mutex> lock(watch_mutex_);
            for (auto& kv : watches_)
                ctxs.push_back(kv.second);
            watches_.clear();
        }
        for (auto& ctx : ctxs)
        {
            if (ctx->watcher)
                ctx->watcher->Cancel();
            ctx->watcher.reset();
        }
        LOG_INFO("[EtcdManager] cancelled {} watcher(s)", ctxs.size());
    }

    // 2. 取消全部 KeepAlive（join 刷新线程）
    {
        std::vector<std::shared_ptr<etcd::KeepAlive>> kas;
        {
            std::lock_guard<std::mutex> lock(keepalive_mutex_);
            for (auto& kv : keepalives_)
                kas.push_back(kv.second);
            keepalives_.clear();
        }
        for (auto& ka : kas)
        {
            try
            {
                ka->Cancel();
            }
            catch (const std::exception& e)
            {
                LOG_WARN("[EtcdManager] KeepAlive cancel: {}", e.what());
            }
        }
        LOG_INFO("[EtcdManager] cancelled {} keepalive(s)", kas.size());
    }

    // 3. 释放连接（此时无 Watch/KeepAlive 线程引用）
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        client_.reset();
        connected_url_.clear();
        connected_.store(false, std::memory_order_release);
        gb::metrics::Registry::Instance().SetGauge("gb_etcd_connected", 0);
    }
    LOG_INFO("[EtcdManager] disconnected");
}

void EtcdManager::Shutdown()
{
    Disconnect();
}

EtcdManager::~EtcdManager()
{
    if (connected_.load(std::memory_order_acquire))
        Disconnect();
}

// ────────────────────────────────────────────────────────────────────────
// KV 操作（异步回调风格）
// ────────────────────────────────────────────────────────────────────────

void EtcdManager::AsyncPut(const std::string& key, const std::string& value, CbVoid cb)
{
    auto client = GetClient();
    auto op     = [key, value](etcd::SyncClient& c) -> etcd::Response { return c.put(key, value); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncPut(const std::string& key, const std::string& value, int64_t lease_id, CbVoid cb)
{
    auto client = GetClient();
    auto op     = [key, value, lease_id](etcd::SyncClient& c) -> etcd::Response { return c.put(key, value, lease_id); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncAdd(const std::string& key, const std::string& value, CbVoid cb)
{
    auto client = GetClient();
    // etcd-cpp-apiv3 的 SyncClient::add 在比较失败分支里仍会写入 value
    // （见 AsyncSetAction 的 failure_put），导致"已存在时失败但仍覆盖原值"。
    // 这里改用显式事务：create_revision == 0 才写入，失败分支不写任何值。
    auto op = [key, value](etcd::SyncClient& c) -> etcd::Response {
        etcdv3::Transaction txn;
        txn.add_compare_create(key, 0 /* 键不存在 */);
        txn.add_success_put(key, value);
        return c.txn(txn);
    };
    auto conv = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (!cb)
                return;
            if (result.hasError())
            {
                cb(EtcdError::RequestFailed);
                return;
            }
            int ec = result.value().error_code;
            if (ec == EtcdError::CompareFailed)
                ec = EtcdError::KeyAlreadyExists;
            cb(ec);
        });
}

void EtcdManager::AsyncModify(const std::string& key, const std::string& value, CbVoid cb)
{
    auto client = GetClient();
    auto op     = [key, value](etcd::SyncClient& c) -> etcd::Response { return c.modify(key, value); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncRm(const std::string& key, CbVoid cb)
{
    auto client = GetClient();
    auto op     = [key](etcd::SyncClient& c) -> etcd::Response { return c.rm(key); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncRmdir(const std::string& key, bool recursive, CbVoid cb)
{
    auto client = GetClient();
    auto op     = [key, recursive](etcd::SyncClient& c) -> etcd::Response { return c.rmdir(key, recursive); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncGet(const std::string& key, CbString cb)
{
    auto client = GetClient();
    auto op     = [key](etcd::SyncClient& c) -> etcd::Response { return c.get(key); };
    // 键不存在时库内已置 error_code = ERROR_KEY_NOT_FOUND(100) → is_ok()==false，
    // 由 RunOpResult 映射为 KeyNotFound，此处仅处理成功路径。
    auto conv   = [](const etcd::Response& resp) -> EtcdResult<std::string> {
        return EtcdResult<std::string>{EtcdError::OK, resp.value().as_string()};
    };
    RunOpResult<std::string>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<std::string>> result) {
            if (!cb)
                return;
            if (result.hasError())
            {
                cb(EtcdError::RequestFailed, {});
                return;
            }
            cb(result.value().error_code, std::move(result.value().value));
        });
}

void EtcdManager::AsyncLs(const std::string& key, CbStringVec cb)
{
    auto client = GetClient();
    auto op     = [key](etcd::SyncClient& c) -> etcd::Response { return c.ls(key); };
    auto conv   = [](const etcd::Response& resp) -> EtcdResult<std::vector<std::string>> {
        auto keys = resp.keys();
        return EtcdResult<std::vector<std::string>>{EtcdError::OK, std::move(keys)};
    };
    RunOpResult<std::vector<std::string>>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<std::vector<std::string>>> result) {
            if (!cb)
                return;
            if (result.hasError())
            {
                cb(EtcdError::RequestFailed, {});
                return;
            }
            cb(result.value().error_code, std::move(result.value().value));
        });
}

// ────────────────────────────────────────────────────────────────────────
// 租约
// ────────────────────────────────────────────────────────────────────────

void EtcdManager::AsyncLeaseGrant(int ttl, CbLeaseGrant cb)
{
    auto client = GetClient();
    auto op     = [ttl](etcd::SyncClient& c) -> etcd::Response { return c.leasegrant(ttl); };
    auto conv   = [](const etcd::Response& resp) -> EtcdResult<LeaseGrantResult> {
        LeaseGrantResult r;
        r.lease_id = resp.value().lease();
        r.ttl      = resp.value().ttl();
        return EtcdResult<LeaseGrantResult>{EtcdError::OK, r};
    };
    RunOpResult<LeaseGrantResult>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<LeaseGrantResult>> result) {
            if (!cb)
                return;
            if (result.hasError())
            {
                cb(LeaseGrantResult{EtcdError::RequestFailed, 0, 0});
                return;
            }
            cb(result.value().value);
        });
}

void EtcdManager::AsyncLeaseRevoke(int64_t lease_id, CbVoid cb)
{
    // 先停止 KeepAlive，再撤销租约
    {
        std::lock_guard<std::mutex> lock(keepalive_mutex_);
        auto it = keepalives_.find(lease_id);
        if (it != keepalives_.end())
        {
            try
            {
                it->second->Cancel();
            }
            catch (const std::exception& e)
            {
                LOG_WARN("[EtcdManager] LeaseRevoke: keepalive cancel: {}", e.what());
            }
            keepalives_.erase(it);
        }
    }

    auto client = GetClient();
    auto op     = [lease_id](etcd::SyncClient& c) -> etcd::Response { return c.leaserevoke(lease_id); };
    auto conv   = [](const etcd::Response&) -> EtcdResult<void> { return {}; };
    RunOpResult<void>(client, op, conv).start(
        [cb = std::move(cb)](async_simple::Try<EtcdResult<void>> result) {
            if (cb)
                cb(result.hasError() ? EtcdError::RequestFailed : result.value().error_code);
        });
}

void EtcdManager::AsyncLeaseKeepAlive(int ttl, CbLeaseGrant cb, std::shared_ptr<void>* keepalive_out)
{
    auto client = GetClient();
    if (!client)
    {
        if (cb)
            cb(LeaseGrantResult{EtcdError::Disconnected, 0, 0});
        return;
    }

    auto op = [ttl](etcd::SyncClient& c) -> etcd::Response { return c.leasegrant(ttl); };

    auto worker = WorkerManager::Instance()->GetCurWorker();

    auto make_keepalive = [this, client, ttl](const etcd::Response& grant_resp) -> LeaseGrantResult {
        LeaseGrantResult r;
        r.lease_id = grant_resp.value().lease();
        r.ttl      = grant_resp.value().ttl();
        if (r.lease_id <= 0)
        {
            r.error_code = EtcdError::RequestFailed;
            return r;
        }
        try
        {
            auto ka = std::make_shared<etcd::KeepAlive>(*client, static_cast<int>(r.ttl),
                                                        r.lease_id);
            {
                std::lock_guard<std::mutex> lock(keepalive_mutex_);
                keepalives_[r.lease_id] = ka;
            }
            LOG_INFO("[EtcdManager] lease {} keepalive started (ttl={})", r.lease_id, r.ttl);
        }
        catch (const std::exception& e)
        {
            LOG_ERROR("[EtcdManager] KeepAlive create failed: {}", e.what());
            r.error_code = EtcdError::RequestFailed;
        }
        return r;
    };

    if (worker)
    {
        auto ex = WorkerExecutor::Current(true);
        // 协程 lambda 必须空捕获 + 全部数据按值参数传递：
        // MSVC 对协程 lambda 的捕获不拷贝进 frame（悬垂引用调用者栈上 closure，
        // 调用者返回后捕获区被覆写 → UAF），而按值参数会正确拷入 frame
        // （RunOp 参数模式已验证）。跨线程恢复的协程禁止捕获。
        auto run = [](EtcdManager* self, SyncClientPtr client, RawOpFn op,
                      decltype(make_keepalive) mk, WorkerExecutor ex, CbLeaseGrant cb,
                      std::shared_ptr<void>* keepalive_out) -> async_simple::coro::Lazy<LeaseGrantResult> {
            try
            {
                auto resp = co_await self->RunOp(client, op);
                if (!resp.is_ok())
                    co_return LeaseGrantResult{MapError(resp.error_code()), 0, 0};
                auto r = mk(resp);
                if (keepalive_out)
                    *keepalive_out = self->GetKeepAlive(r.lease_id);
                co_return r;
            }
            catch (const std::exception&)
            {
                co_return LeaseGrantResult{EtcdError::RequestFailed, 0, 0};
            }
        };
        run(this, client, op, make_keepalive, ex, cb, keepalive_out).start([ex, cb](async_simple::Try<LeaseGrantResult> result) mutable {
            if (!cb)
                return;
            auto r = result.hasError() ? LeaseGrantResult{EtcdError::RequestFailed, 0, 0}
                                       : result.value();
            ex.schedule([cb, r]() { cb(r); });
        });
    }
    else
    {
        // 非 Worker 线程：直接跑协程（EtcdPoolAwaiter 会 inline 回退）。
        // 同上：协程 lambda 空捕获 + 按值参数（避免捕获悬垂）。
        auto run = [](EtcdManager* self, SyncClientPtr client, RawOpFn op,
                      decltype(make_keepalive) mk, CbLeaseGrant cb,
                      std::shared_ptr<void>* keepalive_out) -> async_simple::coro::Lazy<LeaseGrantResult> {
            try
            {
                auto resp = co_await self->RunOp(client, op);
                if (!resp.is_ok())
                    co_return LeaseGrantResult{MapError(resp.error_code()), 0, 0};
                auto r = mk(resp);
                if (keepalive_out)
                    *keepalive_out = self->GetKeepAlive(r.lease_id);
                co_return r;
            }
            catch (const std::exception&)
            {
                co_return LeaseGrantResult{EtcdError::RequestFailed, 0, 0};
            }
        };
        run(this, client, op, make_keepalive, cb, keepalive_out).start([cb](async_simple::Try<LeaseGrantResult> result) {
            if (cb)
                cb(result.hasError() ? LeaseGrantResult{EtcdError::RequestFailed, 0, 0}
                                     : result.value());
        });
    }
}

// ────────────────────────────────────────────────────────────────────────
// Watch（监听）
// ────────────────────────────────────────────────────────────────────────

int64_t EtcdManager::Watch(const std::string& key, bool recursive, EtcdWatchCallback cb)
{
    auto client = GetClient();
    if (!client)
    {
        LOG_WARN("[EtcdManager] Watch while disconnected");
        return -1;
    }
    if (!cb)
    {
        LOG_WARN("[EtcdManager] Watch: empty callback");
        return -1;
    }

    int64_t watch_id = next_watch_id_.fetch_add(1, std::memory_order_relaxed);
    if (watch_id <= 0)
        return -1;

    // 回调投递到发起 Watch 的 Worker（Lua 回调函数归属其 Lua 状态）；
    // 非 Worker 线程（如主线程直接调用）回退到 Main Worker。
    auto cur_worker = WorkerManager::Instance()->GetCurWorker();
    auto ex         = cur_worker ? WorkerExecutor(cur_worker)
                                 : WorkerExecutor::Main(true);
    auto ctx = std::make_shared<WatchCtx>();
    ctx->id  = watch_id;
    ctx->cb  = std::move(cb);

    auto watcher_cb = [this, watch_id, ctx, ex](etcd::Response resp) mutable {
        // 在 watcher 线程执行 —— 只负责回投，不触碰注册表
        ex.schedule([this, watch_id, ctx, resp = std::move(resp)]() mutable {
            // 主线程 Worker 帧循环内执行
            std::shared_ptr<WatchCtx> current;
            {
                std::lock_guard<std::mutex> lock(watch_mutex_);
                auto it = watches_.find(watch_id);
                if (it != watches_.end())
                    current = it->second;
            }
            if (!current)
                return;   // 已取消 / 已注销

            std::vector<EtcdWatchEvent> events;
            int ec = resp.is_ok() ? EtcdError::OK : MapError(resp.error_code());
            if (ec == EtcdError::OK)
                FillWatchEvent(resp, events);

            if (ec != EtcdError::OK)
            {
                // watch 结束/出错 —— 从注册表移除，回调通知
                std::lock_guard<std::mutex> lock(watch_mutex_);
                watches_.erase(watch_id);
                current->watcher.reset();
            }

            if (current->cb)
                current->cb(watch_id, ec, events);
        });
    };

    try
    {
        auto watcher = std::make_shared<etcd::Watcher>(*client, key, watcher_cb, recursive);
        ctx->watcher = watcher;
    }
    catch (const std::exception& e)
    {
        LOG_ERROR("[EtcdManager] Watch create failed for '{}': {}", key, e.what());
        return -1;
    }

    {
        std::lock_guard<std::mutex> lock(watch_mutex_);
        watches_[watch_id] = ctx;
    }
    LOG_INFO("[EtcdManager] watch {} on '{}' (recursive={})", watch_id, key, recursive);
    return watch_id;
}

int64_t EtcdManager::WatchPrefix(const std::string& prefix, EtcdWatchCallback cb)
{
    return Watch(prefix, true, std::move(cb));
}

void EtcdManager::CancelWatch(int64_t watch_id)
{
    if (watch_id <= 0)
        return;

    std::shared_ptr<WatchCtx> ctx;
    {
        std::lock_guard<std::mutex> lock(watch_mutex_);
        auto it = watches_.find(watch_id);
        if (it == watches_.end())
            return;
        ctx = it->second;
        watches_.erase(it);
    }

    if (ctx->watcher)
    {
        ctx->watcher->Cancel();
        ctx->watcher.reset();
    }
    LOG_INFO("[EtcdManager] watch {} cancelled", watch_id);
}

void EtcdManager::FillWatchEvent(const etcd::Response& resp, std::vector<EtcdWatchEvent>& out)
{
    for (const auto& ev : resp.events())
    {
        EtcdWatchEvent e;
        switch (ev.event_type())
        {
        case etcd::Event::EventType::PUT:
            e.type = EtcdEventType::Put;
            break;
        case etcd::Event::EventType::DELETE_:
            e.type = EtcdEventType::Delete;
            break;
        default:
            e.type = EtcdEventType::Invalid;
            break;
        }
        if (ev.has_kv())
        {
            e.key   = ev.kv().key();
            e.value = ev.kv().as_string();
        }
        if (ev.has_prev_kv())
            e.prev_value = ev.prev_kv().as_string();
        out.push_back(std::move(e));
    }
}

// ────────────────────────────────────────────────────────────────────────
// 协程风格（Coro* 桥接 Async* 回调）
// ────────────────────────────────────────────────────────────────────────

async_simple::coro::Lazy<EtcdResult<std::string>> EtcdManager::CoroGet(const std::string& key)
{
    async_simple::Promise<EtcdResult<std::string>> promise;
    auto future = promise.getFuture();
    AsyncGet(key, [promise = std::move(promise)](int ec, std::string value) mutable {
        promise.setValue(EtcdResult<std::string>{ec, std::move(value)});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroPut(const std::string& key,
                                                                const std::string& value)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncPut(key, value, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroPut(const std::string& key,
                                                                const std::string& value,
                                                                int64_t lease_id)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncPut(key, value, lease_id, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroAdd(const std::string& key,
                                                                const std::string& value)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncAdd(key, value, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroModify(const std::string& key,
                                                                   const std::string& value)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncModify(key, value, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroRm(const std::string& key)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncRm(key, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroRmdir(const std::string& key,
                                                                  bool recursive)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncRmdir(key, recursive, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<std::vector<std::string>>> EtcdManager::CoroLs(
    const std::string& key)
{
    async_simple::Promise<EtcdResult<std::vector<std::string>>> promise;
    auto future = promise.getFuture();
    AsyncLs(key, [promise = std::move(promise)](int ec, std::vector<std::string> keys) mutable {
        promise.setValue(EtcdResult<std::vector<std::string>>{ec, std::move(keys)});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdManager::LeaseGrantResult> EtcdManager::CoroLeaseGrant(int ttl)
{
    async_simple::Promise<LeaseGrantResult> promise;
    auto future = promise.getFuture();
    AsyncLeaseGrant(ttl, [promise = std::move(promise)](LeaseGrantResult r) mutable {
        promise.setValue(std::move(r));
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<EtcdResult<void>> EtcdManager::CoroLeaseRevoke(int64_t lease_id)
{
    async_simple::Promise<EtcdResult<void>> promise;
    auto future = promise.getFuture();
    AsyncLeaseRevoke(lease_id, [promise = std::move(promise)](int ec) mutable {
        promise.setValue(EtcdResult<void>{ec});
    });
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<etcd::Response> EtcdManager::CoroRaw(RawOpFn op)
{
    auto client = GetClient();
    co_return co_await RunOp(client, op);
}

// ────────────────────────────────────────────────────────────────────────
// KeepAlive 句柄查询（AsyncLeaseKeepAlive 使用）
// ────────────────────────────────────────────────────────────────────────

std::shared_ptr<void> EtcdManager::GetKeepAlive(int64_t lease_id)
{
    std::lock_guard<std::mutex> lock(keepalive_mutex_);
    auto it = keepalives_.find(lease_id);
    if (it != keepalives_.end())
        return it->second;
    return nullptr;
}

NAMESPACE_END
