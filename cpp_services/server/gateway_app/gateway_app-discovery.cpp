module;

#include <source_location>
#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <mutex>
#include <functional>
module gb.server.gateway.app;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
namespace gb::gateway
{

std::string GameDiscovery::Prefix() const
{
    return gb::GroupServicePrefix(gb::config::ClusterName(), group_, "game");
}

bool GameDiscovery::Start(std::string& err)
{
    if (started_)
        return true;
    if (group_ < 0)
    {
        err = "gateway 未归属任何 group，无法按组发现 game";
        return false;
    }
    auto* etcd = gb::EtcdManager::Instance();
    if (!etcd->IsConnected())
    {
        err = "etcd 未连接，无法发现同组 game（检查 GB_ETCD_URL / etcd.url）";
        return false;
    }

    const std::string prefix = Prefix();
    watch_id_ = etcd->WatchPrefix(
        prefix,
        [this](int64_t id, int ec, const std::vector<gb::EtcdWatchEvent>& events) {
            OnWatch(id, ec, events);
        });
    if (watch_id_ <= 0)
    {
        err = "watch " + prefix + " 失败";
        return false;
    }
    started_ = true;

    // 先 watch 再拉全量：两者之间新注册的实例也会通过 watch 事件补上；
    // 存量实例用 ls + get 补齐，重复 put 由 RegistryCache 幂等覆盖。
    etcd->AsyncLs(prefix, [this](int ec, std::vector<std::string> keys) {
        OnListed(ec, std::move(keys));
    });
    gb::log::Info(std::source_location::current(), "GameDiscovery: watching {} (group={})", prefix, group_);
    return true;
}

void GameDiscovery::Stop()
{
    if (!started_ && watch_id_ <= 0)
        return;
    started_ = false;
    if (watch_id_ > 0)
    {
        gb::EtcdManager::Instance()->CancelWatch(watch_id_);
        watch_id_ = -1;
    }
    cache_.Clear();
}

void GameDiscovery::OnListed(int ec, std::vector<std::string> keys)
{
    if (!started_)
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "GameDiscovery: ls {} failed code={}（后续仅依赖 watch 事件）",
                 Prefix(), ec);
        return;
    }
    auto* etcd = gb::EtcdManager::Instance();
    for (const auto& key : keys)
    {
        etcd->AsyncGet(key, [this, key](int code, std::string value) {
            OnValue(key, code, std::move(value));
        });
    }
}

void GameDiscovery::OnValue(const std::string& key, int ec, std::string value)
{
    if (!started_)
        return;
    if (ec == 0)
        cache_.ApplyPut(key, value);
    else
        cache_.ApplyDelete(key);
    Sync();
}

void GameDiscovery::OnWatch(int64_t watch_id, int ec,
                            const std::vector<gb::EtcdWatchEvent>& events)
{
    if (!started_ || watch_id != watch_id_)
        return;
    if (ec != 0)
    {
        gb::log::Warn(std::source_location::current(), "GameDiscovery: watch {} 结束 code={}（链路表保持现状）", watch_id, ec);
        return;
    }
    if (events.empty())
        return;
    for (const auto& ev : events)
    {
        if (ev.type == gb::EtcdEventType::Put)
            cache_.ApplyPut(ev.key, ev.value);
        else if (ev.type == gb::EtcdEventType::Delete)
            cache_.ApplyDelete(ev.key);
    }
    Sync();
}

void GameDiscovery::Sync()
{
    if (!links_)
        return;
    links_->Sync(cache_.HealthyGames(group_));
}

} // namespace gb::gateway
