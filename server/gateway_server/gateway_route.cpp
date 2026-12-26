#include "gateway_route.h"

#include "app/types.h"

#include <utility>

namespace gb::gateway
{

const char* ForwardKindName(ForwardKind kind)
{
    switch (kind)
    {
        case ForwardKind::Drop:     return "drop";
        case ForwardKind::Local:   return "local";
        case ForwardKind::TcpGame: return "tcp_game";
        case ForwardKind::TcpScene:return "tcp_scene";
        case ForwardKind::Nats:   return "nats";
        default:                   return "unknown";
    }
}

ForwardRouter::ForwardRouter(std::shared_ptr<gb::net::MessageCatalog> catalog,
                             std::map<int, gb::config::RouteRule> routes)
    : catalog_(std::move(catalog)), routes_(std::move(routes))
{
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

    // ② 段位查表
    d.segment = catalog_->SegmentOf(type);
    if (d.segment < 0)
    {
        d.reason = "unknown segment";
        return d;
    }
    if (IsInternalSegment(d.segment))
    {
        d.kind   = ForwardKind::Local;
        d.reason = "internal segment";
        return d;
    }

    const auto it = routes_.find(d.segment);
    if (it == routes_.end())
    {
        d.reason = "segment not registered";
        return d;
    }
    const auto& rule = it->second;
    d.app_type      = rule.app_type;
    d.group_scoped  = rule.group_scoped;

    // ③ TCP 专线段：必须已绑定，且同组校验由 GameLinkManager 的链路表保证
    if (rule.transport == "tcp")
    {
        if (rule.group_scoped && !bound)
        {
            d.reason = "session not bound";
            return d;
        }
        if (rule.app_type == static_cast<int>(APP_GAME))
            d.kind = ForwardKind::TcpGame;
        else if (rule.app_type == static_cast<int>(APP_SCENE))
            d.kind = ForwardKind::TcpScene;
        else
        {
            d.reason = "tcp target not supported";
            return d;
        }
        d.reason = "tcp " + rule.name;
        return d;
    }

    // NATS 旁路：Go 服务（mail / chat），不限组
    if (rule.transport == "nats")
    {
        if (rule.subject.empty())
        {
            d.reason = "nats subject missing";
            return d;
        }
        d.kind    = ForwardKind::Nats;
        d.subject = rule.subject;
        d.reason  = "nats " + rule.name;
        return d;
    }

    d.reason = "unsupported transport: " + rule.transport;
    return d;
}

} // namespace gb::gateway
