#include "game_link_manager.h"

#include "log/log.h"
#include "network/manager/network_manager.h"

namespace gb::gateway
{

uint64_t GameLinkManager::KeyOf(int group, int instance)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(group)) << 32) |
           static_cast<uint32_t>(instance);
}

bool GameLinkManager::Start(std::string& err)
{
    if (links_.empty())
    {
        err = "no game link in this group";
        return false;
    }
    if (client_)
        return true;

    gb::ClientOptions opts;
    opts.work_thread_num     = 1;
    opts.callback_thread_num = 1;
    opts.no_delay            = true;
    opts.keep_alive_time     = -1;
    client_ = std::make_unique<gb::Client>(opts);

    // 回包（EchoMessage 等）与客户端消息共用同一套 Listen/Dispatch。
    gb::NetworkManager::Instance()->Init(client_.get());
    client_->SetConnnectCallBack([](const gb::SessionPtr& s) {
        LOG_INFO("GameLinkManager: connected {}", s->remote_endpoint().address().to_string());
    });
    client_->SetCloseCallBack([](const gb::SessionPtr& s) {
        LOG_WARN("GameLinkManager: link closed {}", s->remote_endpoint().address().to_string());
    });

    for (auto& link : links_)
    {
        link.key = KeyOf(group_, link.instance);
        client_->Connect(link.key, link.addr);
        LOG_INFO("GameLinkManager: group={} game[{}] -> {}", group_, link.instance, link.addr);
    }
    return true;
}

void GameLinkManager::Stop()
{
    client_.reset();
}

bool GameLinkManager::Has(int game_instance) const
{
    for (const auto& l : links_)
    {
        if (l.instance == game_instance)
            return true;
    }
    return false;
}

bool GameLinkManager::Send(int game_instance, const gb::Meta& meta,
                           const google::protobuf::Message& msg)
{
    if (!client_)
        return false;
    for (const auto& l : links_)
    {
        if (l.instance != game_instance)
            continue;
        client_->Send(l.key, &meta, &msg);
        return true;
    }
    LOG_WARN("GameLinkManager: game[{}] 不在本组链路表中，拒绝跨组转发", game_instance);
    return false;
}

} // namespace gb::gateway
