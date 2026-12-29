module;

#include <string>
#include <vector>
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
#include <memory>
#include <mutex>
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
// KV 操作（异步回调风格）：Put/Add/Modify/Rm/Rmdir/Get/Ls。

namespace gb {// ────────────────────────────────────────────────────────────────────────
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

}
