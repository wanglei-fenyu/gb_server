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

ServiceDirectory::ServiceDirectory(std::string prefix) : prefix_(std::move(prefix)) {}

ServiceDirectory::~ServiceDirectory()
{
    Stop();
}

bool ServiceDirectory::Start(std::string& err)
{
    if (started_)
        return true;
    if (prefix_.empty())
    {
        err = "service_directory: 前缀为空";
        return false;
    }
    auto* etcd = EtcdManager::Instance();
    if (!etcd->IsConnected())
    {
        err = "etcd 未连接，无法发现服务 " + prefix_;
        return false;
    }

    watch_id_ = etcd->WatchPrefix(
        prefix_,
        [this](int64_t id, int ec, const std::vector<EtcdWatchEvent>& events) {
            OnWatch(id, ec, events);
        });
    if (watch_id_ <= 0)
    {
        err = "watch " + prefix_ + " 失败";
        return false;
    }
    started_ = true;

    // 先 watch 再拉全量：两者之间新注册的实例由 watch 事件补上，
    // 存量实例用 ls + get 补齐；重复 put 由 RegistryCache 幂等覆盖。
    etcd->AsyncLs(prefix_, [this](int ec, std::vector<std::string> keys) {
        OnListed(ec, std::move(keys));
    });
    gb::log::Info(std::source_location::current(), "ServiceDirectory: watching {}", prefix_);
    return true;
}

void ServiceDirectory::Stop()
{
    started_ = false;
    if (watch_id_ > 0)
    {
        EtcdManager::Instance()->CancelWatch(watch_id_);
        watch_id_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cache_.Clear();
        snapshot_.clear();
    }
}

std::vector<ServiceInstance> ServiceDirectory::Instances() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

std::vector<ServiceInstance> ServiceDirectory::Instances(const std::string& service,
                                                         int                group) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ServiceInstance> out;
    out.reserve(snapshot_.size());
    for (const auto& inst : snapshot_)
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
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.ApplyPut(key, value);
    RebuildLocked();
}

void ServiceDirectory::ApplyDelete(const std::string& key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cache_.ApplyDelete(key);
    RebuildLocked();
}

void ServiceDirectory::OnListed(int ec, std::vector<std::string> keys)
{
    if (!started_)
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "ServiceDirectory: ls {} failed code={}（后续仅依赖 watch 事件）",
                 prefix_, ec);
        return;
    }
    auto* etcd = EtcdManager::Instance();
    for (const auto& key : keys)
    {
        etcd->AsyncGet(key, [this, key](int code, std::string value) {
            OnValue(key, code, std::move(value));
        });
    }
}

void ServiceDirectory::OnValue(const std::string& key, int ec, std::string value)
{
    if (!started_)
        return;
    if (ec == 0)
        ApplyPut(key, value);
    else
        ApplyDelete(key);
}

void ServiceDirectory::OnWatch(int64_t watch_id, int ec,
                               const std::vector<EtcdWatchEvent>& events)
{
    if (!started_ || watch_id != watch_id_)
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "ServiceDirectory: watch {} 结束 code={}（目录保持现有快照）",
                 watch_id, ec);
        return;
    }
    if (events.empty())
        return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& ev : events)
        {
            if (ev.type == EtcdEventType::Put)
                cache_.ApplyPut(ev.key, ev.value);
            else if (ev.type == EtcdEventType::Delete)
                cache_.ApplyDelete(ev.key);
        }
        RebuildLocked();
    }
}

void ServiceDirectory::RebuildLocked()
{
    snapshot_ = cache_.All();
    std::sort(snapshot_.begin(), snapshot_.end(),
              [](const ServiceInstance& a, const ServiceInstance& b) {
                  if (a.group != b.group)
                      return a.group < b.group;
                  if (a.service != b.service)
                      return a.service < b.service;
                  return a.instance < b.instance;
              });
}

} // namespace gb
