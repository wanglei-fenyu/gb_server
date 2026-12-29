module;

#include <source_location>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <stdexcept>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/coro/Lazy.h>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <functional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <coroutine>
#include <exception>
#include <optional>
module gb.middleware.etcd;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
// 租约：授予、撤销与 KeepAlive 自动续约。

namespace gb {// ────────────────────────────────────────────────────────────────────────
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
                gb::log::Warn(std::source_location::current(), "[EtcdManager] LeaseRevoke: keepalive cancel: {}", e.what());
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

    // 当前线程在 Worker 上时回调投回该 Worker；否则保持同步直接回调（与旧语义一致）。
    const auto& hooks  = GetEtcdRuntimeHooks();
    EtcdPoster  poster = hooks.current_poster ? hooks.current_poster() : EtcdPoster{};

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
            gb::log::Info(std::source_location::current(), "[EtcdManager] lease {} keepalive started (ttl={})", r.lease_id, r.ttl);
        }
        catch (const std::exception& e)
        {
            gb::log::Error(std::source_location::current(), "[EtcdManager] KeepAlive create failed: {}", e.what());
            r.error_code = EtcdError::RequestFailed;
        }
        return r;
    };

    if (poster)
    {
        // 协程 lambda 必须空捕获 + 全部数据按值参数传递：
        // MSVC 对协程 lambda 的捕获不拷贝进 frame（悬垂引用调用者栈上 closure，
        // 调用者返回后捕获区被覆写 → UAF），而按值参数会正确拷入 frame
        // （RunOp 参数模式已验证）。跨线程恢复的协程禁止捕获。
        auto run = [](EtcdManager* self, SyncClientPtr client, RawOpFn op,
                      decltype(make_keepalive) mk, EtcdPoster poster, CbLeaseGrant cb,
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
        run(this, client, op, make_keepalive, poster, cb, keepalive_out).start([poster, cb](async_simple::Try<LeaseGrantResult> result) mutable {
            if (!cb)
                return;
            auto r = result.hasError() ? LeaseGrantResult{EtcdError::RequestFailed, 0, 0}
                                       : result.value();
            poster([cb, r]() { cb(r); });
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

}
