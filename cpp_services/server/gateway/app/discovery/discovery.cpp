module;

#include <source_location>
#include <memory>
#include <string>
#include <utility>
#include <vector>
module gb.server.gateway.app;
import gb.base.config;
import gb.base.log;
import gb.middleware.etcd;
import gb.server.gateway.core;
import :link;
namespace gb::gateway
{

GameDiscovery::~GameDiscovery()
{
    Stop();
}

std::string GameDiscovery::Prefix() const
{
    return gb::GroupServicePrefix(gb::config::ClusterName(), group_, "game");
}

bool GameDiscovery::Start(std::string& err)
{
    if (group_ < 0)
    {
        err = "gateway 未归属任何 group，无法按组发现 game";
        return false;
    }
    if (!directory_)
        directory_ = std::make_shared<gb::ServiceDirectory>(Prefix());
    const bool ok = directory_->Start(err);
    if (ok)
    {
        gb::log::Info(std::source_location::current(), "GameDiscovery: watching {} (group={})", Prefix(), group_);
    }
    return ok;
}

void GameDiscovery::Stop()
{
    if (directory_)
        directory_->Stop();
}

void GameDiscovery::Sync()
{
    if (!links_ || !directory_)
        return;
    links_->Sync(directory_->Instances("game", group_));
}

DbDiscovery::DbDiscovery()
    : directory_(std::make_shared<gb::ServiceDirectory>(
          gb::ServicePrefix(gb::config::ClusterName(), "db")))
{
}

DbDiscovery::~DbDiscovery()
{
    Stop();
}

std::string DbDiscovery::Prefix() const
{
    return gb::ServicePrefix(gb::config::ClusterName(), "db");
}

bool DbDiscovery::Start(std::string& err)
{
    if (!directory_)
    {
        err = "db discovery: directory not initialized";
        return false;
    }
    const bool ok = directory_->Start(err);
    if (ok)
        gb::log::Info(std::source_location::current(), "DbDiscovery: watching {}", Prefix());
    return ok;
}

void DbDiscovery::Stop()
{
    if (directory_)
        directory_->Stop();
}

std::vector<int> DbDiscovery::InstanceIds() const
{
    std::vector<int> ids;
    if (!directory_)
        return ids;
    const auto instances = directory_->Instances("db");
    ids.reserve(instances.size());
    for (const auto& inst : instances)
    {
        if (inst.instance > 0)
            ids.push_back(inst.instance);
    }
    return ids;
}

} // namespace gb::gateway
