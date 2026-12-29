module;
#include <source_location>
#include <glaze/glaze.hpp>
#include <algorithm>

#include <string>
#include <vector>
#include <utility>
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
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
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

std::string ServiceKeyPrefix(const std::string& cluster)
{
    return "/" + cluster + "/services/";
}

std::string GroupKeyPrefix(const std::string& cluster)
{
    return "/" + cluster + "/groups/";
}

std::string ServiceKey(const std::string& cluster, const std::string& service, int instance)
{
    return ServiceKeyPrefix(cluster) + service + "/" + std::to_string(instance);
}

std::string ServicePrefix(const std::string& cluster, const std::string& service)
{
    return ServiceKeyPrefix(cluster) + service + "/";
}

std::string GroupKey(const std::string& cluster, int group, const std::string& service, int instance)
{
    return GroupKeyPrefix(cluster) + std::to_string(group) + "/" +
           service + "/" + std::to_string(instance);
}

std::string GroupServicePrefix(const std::string& cluster, int group, const std::string& service)
{
    return GroupKeyPrefix(cluster) + std::to_string(group) + "/" +
           service + "/";
}

std::vector<std::string> RegistrationKeys(const std::string& cluster, const ServiceInstance& inst)
{
    std::vector<std::string> keys;
    keys.reserve(2);
    keys.push_back(ServiceKey(cluster, inst.service, inst.instance));
    if (inst.group >= 0)
        keys.push_back(GroupKey(cluster, inst.group, inst.service, inst.instance));
    return keys;
}

bool EncodeServiceInstance(const ServiceInstance& in, std::string& out)
{
    out.clear();
    return !glz::write_json(in, out);
}

bool DecodeServiceInstance(const std::string& json, ServiceInstance& out)
{
    auto parsed = glz::read_json<ServiceInstance>(json);
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return out.app_type > 0 && out.instance > 0 && !out.service.empty();
}

void RegistryCache::ApplyPut(const std::string& key, const std::string& value)
{
    ServiceInstance inst;
    if (!DecodeServiceInstance(value, inst))
    {
        // 非法值等同删除，避免脏数据留在发现列表里
        ApplyDelete(key);
        return;
    }
    ApplyDelete(key);
    entries_.emplace_back(key, std::move(inst));
}

void RegistryCache::ApplyDelete(const std::string& key)
{
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&key](const auto& kv) { return kv.first == key; }),
                   entries_.end());
}

void RegistryCache::Clear()
{
    entries_.clear();
}

std::vector<ServiceInstance> RegistryCache::HealthyGames(int group) const
{
    std::vector<ServiceInstance> out;
    for (const auto& [key, inst] : entries_)
    {
        if (inst.service == "game" && inst.group == group)
            out.push_back(inst);
    }
    std::sort(out.begin(), out.end(), [](const ServiceInstance& a, const ServiceInstance& b) {
        return a.instance < b.instance;
    });
    return out;
}

std::vector<ServiceInstance> RegistryCache::HealthyGateways(int group) const
{
    std::vector<ServiceInstance> out;
    for (const auto& [key, inst] : entries_)
    {
        if (inst.service == "gateway" && inst.group == group)
            out.push_back(inst);
    }
    std::sort(out.begin(), out.end(), [](const ServiceInstance& a, const ServiceInstance& b) {
        return a.instance < b.instance;
    });
    return out;
}

std::vector<ServiceInstance> RegistryCache::All() const
{
    std::vector<ServiceInstance> out;
    out.reserve(entries_.size());
    for (const auto& [key, inst] : entries_)
        out.push_back(inst);
    return out;
}

ServiceRegistry::~ServiceRegistry()
{
    Stop();
}

bool ServiceRegistry::Start(const Options& opts, std::string& err)
{
    if (opts.etcd_url.empty())
    {
        err = "service_registry: etcd_url 为空";
        return false;
    }
    if (opts.ttl_sec < 1)
    {
        err = "service_registry: ttl_sec 非法";
        return false;
    }
    if (opts.cluster.empty())
    {
        err = "service_registry: cluster 为空（应由 GB_CLUSTER / config.yml cluster 提供）";
        return false;
    }
    auto* mgr = EtcdManager::Instance();
    if (const int rc = mgr->Connect(opts.etcd_url); rc != 0)
    {
        err = "service_registry: etcd 连接失败 code=" + std::to_string(rc);
        return false;
    }
    etcd_url_ = opts.etcd_url;
    cluster_  = opts.cluster;
    started_  = true;

    // 回调在发起调用的 Worker 帧循环执行，故此处只发起、不阻塞等待。
    mgr->AsyncLeaseKeepAlive(opts.ttl_sec,
        [this](EtcdManager::LeaseGrantResult r) {
            if (r.error_code != 0 || r.lease_id <= 0)
            {
                gb::log::Error(std::source_location::current(), "service_registry: lease grant failed code={}", r.error_code);
                return;
            }
            lease_id_ = r.lease_id;
            gb::log::Info(std::source_location::current(), "service_registry: lease ready id={}", lease_id_);
            if (!local_.service.empty())
            {
                std::string ignored;
                WriteKeys(ignored);
            }
        },
        &keepalive_);
    return true;
}

bool ServiceRegistry::Register(const ServiceInstance& inst, std::string& err)
{
    if (!started_)
    {
        err = "service_registry: 尚未 Start";
        return false;
    }
    if (inst.service.empty() || inst.app_type <= 0 || inst.instance <= 0)
    {
        err = "service_registry: 实例字段非法";
        return false;
    }
    local_ = inst;
    return WriteKeys(err);
}

bool ServiceRegistry::UpdateLoad(int load, int capacity, std::string& err)
{
    if (local_.service.empty())
    {
        err = "service_registry: 尚未 Register";
        return false;
    }
    local_.load     = load;
    local_.capacity = capacity;
    return WriteKeys(err);
}

bool ServiceRegistry::WriteKeys(std::string& err)
{
    if (lease_id_ <= 0)
        return true; // lease 回调到达后补发

    std::string value;
    if (!EncodeServiceInstance(local_, value))
    {
        err = "service_registry: 序列化实例失败";
        return false;
    }
    auto* mgr = EtcdManager::Instance();
    for (const std::string& key : RegistrationKeys(cluster_, local_))
    {
        mgr->AsyncPut(key, value, lease_id_, [key](int code) {
            if (code != 0)
                gb::log::Error(std::source_location::current(), "service_registry: put {} failed code={}", key, code);
        });
    }
    return true;
}

void ServiceRegistry::Stop()
{
    if (!started_)
        return;
    if (lease_id_ > 0)
    {
        EtcdManager::Instance()->AsyncLeaseRevoke(lease_id_, [](int code) {
            if (code != 0)
                gb::log::Warn(std::source_location::current(), "service_registry: revoke lease failed code={}", code);
        });
        lease_id_ = 0;
    }
    keepalive_.reset();
    started_ = false;
    cluster_.clear();
    local_   = ServiceInstance{};
}

} // namespace gb
