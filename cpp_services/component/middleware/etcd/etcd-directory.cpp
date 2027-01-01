module;
#include <source_location>
#include <algorithm>

#include <string>
#include <vector>
#include <mutex>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <functional>
#include <memory>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
module gb.middleware.etcd;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
namespace gb
{

// 目录共享状态：异步回调持有 shared_ptr<Core>，晚到回调不会访问已析构的 ServiceDirectory。
struct ServiceDirectory::Core
{
    explicit Core(std::string p)
        : prefix(std::move(p))
        , snapshot(std::make_shared<const std::vector<ServiceInstance>>())
    {
    }

    void RebuildLocked()
    {
        auto next = std::make_shared<std::vector<ServiceInstance>>(cache.All());
        std::sort(next->begin(), next->end(),
                  [](const ServiceInstance& a, const ServiceInstance& b) {
                      if (a.group != b.group)
                          return a.group < b.group;
                      if (a.service != b.service)
                          return a.service < b.service;
                      return a.instance < b.instance;
                  });
        snapshot.store(std::move(next), std::memory_order_release);
    }

    void ApplyPut(const std::string& key, const std::string& value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.ApplyPut(key, value);
        RebuildLocked();
    }

    void ApplyDelete(const std::string& key)
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.ApplyDelete(key);
        RebuildLocked();
    }

    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.Clear();
        snapshot.store(std::make_shared<const std::vector<ServiceInstance>>(),
                       std::memory_order_release);
    }

    std::string           prefix;
    RegistryCache         cache;
    mutable std::mutex    mutex;
    std::atomic<std::shared_ptr<const std::vector<ServiceInstance>>> snapshot;
    std::atomic<bool>     started{false};
    std::atomic<bool>     stopped{false};
    std::atomic<int64_t>  watch_id{-1};
};

ServiceDirectory::ServiceDirectory(std::string prefix)
    : core_(std::make_shared<Core>(std::move(prefix)))
{
}

ServiceDirectory::~ServiceDirectory()
{
    Stop();
}

const std::string& ServiceDirectory::Prefix() const
{
    return core_->prefix;
}

bool ServiceDirectory::Started() const
{
    return core_->started.load(std::memory_order_acquire);
}

bool ServiceDirectory::Start(std::string& err)
{
    if (core_->started.load(std::memory_order_acquire))
        return true;
    if (core_->prefix.empty())
    {
        err = "service_directory: 前缀为空";
        return false;
    }
    auto* etcd = EtcdManager::Instance();
    if (!etcd->IsConnected())
    {
        err = "etcd 未连接，无法发现服务 " + core_->prefix;
        return false;
    }

    core_->stopped.store(false, std::memory_order_release);

    const std::string prefix = core_->prefix;
    const int64_t watch_id = etcd->WatchPrefix(
        prefix,
        [core = core_](int64_t id, int ec, const std::vector<EtcdWatchEvent>& events) {
            OnWatch(core, id, ec, events);
        });
    if (watch_id <= 0)
    {
        err = "watch " + prefix + " 失败";
        return false;
    }
    core_->watch_id.store(watch_id, std::memory_order_release);
    core_->started.store(true, std::memory_order_release);

    // 先 watch 再拉全量：两者之间新注册的实例由 watch 事件补上，
    // 存量实例用 ls + get 补齐；重复 put 由 RegistryCache 幂等覆盖。
    etcd->AsyncLs(prefix, [core = core_](int ec, std::vector<std::string> keys) {
        OnListed(core, ec, std::move(keys));
    });
    gb::log::Info(std::source_location::current(), "ServiceDirectory: watching {}", prefix);
    return true;
}

void ServiceDirectory::Stop()
{
    core_->started.store(false, std::memory_order_release);
    core_->stopped.store(true, std::memory_order_release);
    const int64_t watch_id = core_->watch_id.exchange(-1, std::memory_order_acq_rel);
    if (watch_id > 0)
        EtcdManager::Instance()->CancelWatch(watch_id);
    core_->Clear();
}

std::vector<ServiceInstance> ServiceDirectory::Instances() const
{
    if (auto snapshot = core_->snapshot.load(std::memory_order_acquire))
        return *snapshot;
    return {};
}

std::vector<ServiceInstance> ServiceDirectory::Instances(const std::string& service,
                                                         int                group) const
{
    std::vector<ServiceInstance> out;
    auto snapshot = core_->snapshot.load(std::memory_order_acquire);
    if (!snapshot)
        return out;
    out.reserve(snapshot->size());
    for (const auto& inst : *snapshot)
    {
        if (!service.empty() && inst.service != service)
            continue;
        if (group >= 0 && inst.group != group)
            continue;
        out.push_back(inst);
    }
    return out;
}

void ServiceDirectory::ApplyPut(const std::string& key, const std::string& value)
{
    core_->ApplyPut(key, value);
}

void ServiceDirectory::ApplyDelete(const std::string& key)
{
    core_->ApplyDelete(key);
}

// ── 回调处理（静态函数，只依赖 Core 共享状态） ─────────────────────

void ServiceDirectory::OnListed(const std::shared_ptr<Core>& core, int ec,
                                std::vector<std::string> keys)
{
    if (!core->started.load(std::memory_order_acquire) ||
        core->stopped.load(std::memory_order_acquire))
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "ServiceDirectory: ls {} failed code={}（后续仅依赖 watch 事件）",
                 core->prefix, ec);
        return;
    }
    auto* etcd = EtcdManager::Instance();
    for (const auto& key : keys)
    {
        etcd->AsyncGet(key, [core, key](int code, std::string value) {
            OnValue(core, key, code, std::move(value));
        });
    }
}

void ServiceDirectory::OnValue(const std::shared_ptr<Core>& core, const std::string& key,
                               int ec, std::string value)
{
    if (!core->started.load(std::memory_order_acquire) ||
        core->stopped.load(std::memory_order_acquire))
        return;
    if (ec == 0)
        core->ApplyPut(key, value);
    else
        core->ApplyDelete(key);
}

void ServiceDirectory::OnWatch(const std::shared_ptr<Core>& core, int64_t watch_id, int ec,
                               const std::vector<EtcdWatchEvent>& events)
{
    if (!core->started.load(std::memory_order_acquire) ||
        core->stopped.load(std::memory_order_acquire))
        return;
    if (watch_id != core->watch_id.load(std::memory_order_acquire))
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "ServiceDirectory: watch {} 结束 code={}（目录保持现有快照）",
                 watch_id, ec);
        return;
    }
    if (events.empty())
        return;

    std::lock_guard<std::mutex> lock(core->mutex);
    for (const auto& ev : events)
    {
        if (ev.type == EtcdEventType::Put)
            core->cache.ApplyPut(ev.key, ev.value);
        else if (ev.type == EtcdEventType::Delete)
            core->cache.ApplyDelete(ev.key);
    }
    core->RebuildLocked();
}

} // namespace gb
