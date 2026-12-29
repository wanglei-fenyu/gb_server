module;

#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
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
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <coroutine>
#include <exception>
#include <optional>
module gb.middleware.etcd;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
// 协程风格接口（Coro* 桥接 Async* 回调）与 KeepAlive 句柄查询。

namespace gb {// ────────────────────────────────────────────────────────────────────────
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

}
