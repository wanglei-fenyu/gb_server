module;
#include <utility>

#include <string>
#include <memory>
#include <map>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <vector>
#include <mutex>
#include <unordered_map>
module gb.server.gateway.core;
import gb.contracts;
import gb.net.io;
namespace gb::gateway
{

const char* ForwardKindName(ForwardKind kind)
{
    switch (kind)
    {
        case ForwardKind::Drop:     return "drop";
        case ForwardKind::Local:   return "local";
        case ForwardKind::TcpGame: return "tcp_game";
        case ForwardKind::Nats:   return "nats";
        default:                   return "unknown";
    }
}

ForwardRouter::ForwardRouter(std::shared_ptr<gb::net::MessageCatalog> catalog,
                             std::map<std::string, int> app_type_by_name)
    : catalog_(std::move(catalog)), app_type_by_name_(std::move(app_type_by_name))
{
}

int ForwardRouter::AppTypeOf(const std::string& name) const
{
    const auto it = app_type_by_name_.find(name);
    return it == app_type_by_name_.end() ? 0 : it->second;
}

ForwardDecision ForwardRouter::Decide(uint32_t type, bool bound) const
{
    ForwardDecision d;
    if (!catalog_)
    {
        d.reason = "catalog not loaded";
        return d;
    }

    // ① 黑名单优先级最高
    if (catalog_->IsBlacklisted(type))
    {
        d.reason = "blacklisted";
        return d;
    }

    // ② 按编号查清单：清单条目本身就是段位路由规则（唯一事实源）
    const gb::net::MessageEntry* entry = catalog_->Find(type);
    if (!entry)
    {
        d.reason = "message not registered";
        return d;
    }
    d.segment = entry->segment;
    if (IsInternalSegment(d.segment))
    {
        d.kind   = ForwardKind::Local;
        d.reason = "internal segment";
        return d;
    }

    d.app_type     = AppTypeOf(entry->app);
    d.group_scoped = entry->group_scoped;

    // ③ 客户端直连段（scene KCP）：gate 不维护到 scene 的 TCP 链路，
    //    gate 与 scene 之间只有 NATS（玩家离线组广播）；这类消息由客户端直连送达。
    if (entry->transport == "direct")
    {
        d.reason = "direct " + entry->app + " (gate does not forward)";
        return d; // kind 保持 Drop
    }

    // ④ TCP 专线段：只有同组 game，必须已绑定；同组校验由 GameLinkManager 链路表保证
    if (entry->transport == "tcp")
    {
        if (d.group_scoped && !bound)
        {
            d.reason = "session not bound";
            return d;
        }
        if (d.app_type != static_cast<int>(APP_GAME))
        {
            d.reason = "tcp target not supported";
            return d;
        }
        d.kind  = ForwardKind::TcpGame;
        d.reason = "tcp " + entry->app;
        return d;
    }

    // NATS 旁路：Go 服务（mail / chat），不限组
    if (entry->transport == "nats")
    {
        if (entry->subject.empty())
        {
            d.reason = "nats subject missing";
            return d;
        }
        d.kind    = ForwardKind::Nats;
        d.subject = entry->subject;
        d.reason  = "nats " + entry->app;
        return d;
    }

    d.reason = "unsupported transport: " + entry->transport;
    return d;
}

} // namespace gb::gateway
