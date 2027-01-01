module;

#include <source_location>
#include <memory>
#include <string>
#include <utility>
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

} // namespace gb::gateway
