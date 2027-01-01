module;
#include <source_location>
#include <map>
#include <set>
#include <utility>

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <functional>
module gb.server.gateway.app;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.base;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.worker;
import gb.server.gateway.core;
namespace gb::gateway
{

namespace
{

/// 会话是 IO 对象，断开统一投递到它自己的 io_context 执行，避免跨线程操作 socket。
void CloseSessionAsync(const gb::SessionPtr& session)
{
    if (!session || session->is_closed())
        return;
    Asio::post(session->ioservice(), [session]() { session->ShutDown(); });
}

} // namespace

uint64_t GameLinkManager::KeyOf(int group, int instance)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(group)) << 32) |
           static_cast<uint32_t>(instance);
}

GameLinkManager::LinkSnapshot GameLinkManager::LoadLinks() const
{
    return links_.load(std::memory_order_acquire);
}

std::shared_ptr<gb::Client> GameLinkManager::LoadClient() const
{
    return client_.load(std::memory_order_acquire);
}

void GameLinkManager::Start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (client_.load(std::memory_order_acquire))
        return;

    gb::ClientOptions opts;
    opts.work_thread_num     = 1;
    opts.callback_thread_num = 1;
    opts.no_delay            = true;
    opts.keep_alive_time     = -1;
    auto client = std::make_shared<gb::Client>(opts);

    // 回包（EchoMessage 等）与客户端消息共用同一套 Listen/Dispatch。
    gb::NetworkManager::Instance()->Init(client.get());
    client->SetConnnectCallBack([](const gb::SessionPtr& s) {
        gb::log::Info(std::source_location::current(), "GameLinkManager: connected {}", s->remote_endpoint().address().to_string());
    });
    client->SetCloseCallBack([](const gb::SessionPtr& s) {
        gb::log::Warn(std::source_location::current(), "GameLinkManager: link closed {}", s->remote_endpoint().address().to_string());
    });
    client_.store(std::move(client), std::memory_order_release);
}

void GameLinkManager::Stop()
{
    std::lock_guard<std::mutex> lock(mutex_);
    links_.store(std::make_shared<const LinkList>(), std::memory_order_release);
    client_.store(nullptr, std::memory_order_release);
}

bool GameLinkManager::Has(int game_instance) const
{
    const auto links = LoadLinks();
    if (!links)
        return false;
    for (const auto& l : *links)
    {
        if (l.instance == game_instance)
            return true;
    }
    return false;
}

bool GameLinkManager::Send(int game_instance, const gb::Meta& meta,
                           const google::protobuf::Message& msg)
{
    const auto client = LoadClient();
    const auto links  = LoadLinks();
    if (!client || !links)
        return false;
    for (const auto& l : *links)
    {
        if (l.instance != game_instance)
            continue;
        client->Send(l.key, &meta, &msg);
        return true;
    }
    gb::log::Warn(std::source_location::current(), "GameLinkManager: game[{}] 不在本组链路表中，拒绝跨组转发", game_instance);
    return false;
}

int GameLinkManager::InstanceOfSession(const gb::SessionPtr& session) const
{
    if (!session)
        return 0;
    const auto client = LoadClient();
    const auto links  = LoadLinks();
    if (!client || !links)
        return 0;
    for (const auto& l : *links)
    {
        if (client->GetSession(l.key) == session)
            return l.instance;
    }
    return 0;
}

void GameLinkManager::Sync(const std::vector<gb::ServiceInstance>& games)
{
    std::vector<GameLink> desired;
    desired.reserve(games.size());
    for (const auto& g : games)
    {
        if (g.service != "game" || g.group != group_ || g.instance <= 0 || g.tcp_addr.empty())
            continue;
        desired.push_back(GameLink{g.instance, g.tcp_addr, KeyOf(group_, g.instance)});
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto client = LoadClient();
    if (!client)
        return;

    const auto current = LoadLinks();
    const GameLinkChanges changes = DiffGameLinks(current ? *current : LinkList{}, desired);
    if (changes.added.empty() && changes.changed.empty() && changes.removed.empty())
    {
        // 发现结果没变（例如 game 的负载更新触发了同值 PUT）：只补连意外断开的连接。
        for (const auto& link : *current)
        {
            const auto session = client->GetSession(link.key);
            if (!session || session->is_closed())
            {
                client->Connect(link.key, link.addr);
                gb::log::Info(std::source_location::current(), "GameLinkManager: group={} game[{}] 重连 -> {}",
                         group_, link.instance, link.addr);
            }
        }
        return;
    }

    std::set<int> added;
    std::set<int> changed;
    std::set<int> removed;
    std::map<int, std::string> changed_addr;
    for (const auto& l : changes.added)
        added.insert(l.instance);
    for (const auto& l : changes.changed)
    {
        changed.insert(l.instance);
        changed_addr[l.instance] = l.addr;
    }
    for (const auto& l : changes.removed)
        removed.insert(l.instance);

    // 先断开下线与地址变化的旧连接。
    for (const auto& old : *current)
    {
        if (removed.count(old.instance))
        {
            CloseSessionAsync(client->GetSession(old.key));
            gb::log::Info(std::source_location::current(), "GameLinkManager: group={} game[{}] 下线（etcd 键删除 / 租约过期）addr={}",
                     group_, old.instance, old.addr);
        }
        else if (changed.count(old.instance))
        {
            CloseSessionAsync(client->GetSession(old.key));
            gb::log::Info(std::source_location::current(), "GameLinkManager: group={} game[{}] 地址变化 {} -> {}",
                     group_, old.instance, old.addr, changed_addr[old.instance]);
        }
    }

    // 原子发布新链路快照；读路径无需加锁。
    links_.store(std::make_shared<const LinkList>(desired), std::memory_order_release);

    // 再按新表建连：新增 / 地址变化需要 Connect；未变化但连接已断的也补连。
    for (const auto& link : desired)
    {
        if (added.count(link.instance))
        {
            client->Connect(link.key, link.addr);
            gb::log::Info(std::source_location::current(), "GameLinkManager: group={} game[{}] 发现并连接 -> {}",
                     group_, link.instance, link.addr);
            continue;
        }
        if (changed.count(link.instance))
        {
            client->Connect(link.key, link.addr);
            continue;
        }
        const auto session = client->GetSession(link.key);
        if (!session || session->is_closed())
        {
            client->Connect(link.key, link.addr);
            gb::log::Info(std::source_location::current(), "GameLinkManager: group={} game[{}] 重连 -> {}",
                     group_, link.instance, link.addr);
        }
    }
}

std::size_t GameLinkManager::LinkCount() const
{
    const auto links = LoadLinks();
    return links ? links->size() : 0;
}

} // namespace gb::gateway
