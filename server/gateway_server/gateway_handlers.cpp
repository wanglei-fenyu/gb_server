#include "gateway_handlers.h"

#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "middleware/nats/nats_manager.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "observability/metrics.h"

#include <utility>
#include <vector>

namespace gb::gateway
{

namespace
{
constexpr int64_t kPendingTtlMs = 30000;

void IncDropped(const std::string& reason)
{
    gb::metrics::Registry::Instance().Inc("gb_gateway_msg_dropped_total",
                                          {{"reason", reason}});
}
} // namespace

Pong GatewayHandlers::BuildPong(const Ping& ping)
{
    Pong pong;
    pong.set_timestamp_ms(ping.timestamp_ms());
    return pong;
}

gb::Meta GatewayHandlers::ForwardMeta(uint32_t type, uint64_t player_id, uint64_t sequence)
{
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.user_unique_id = player_id;
    meta.type           = type;
    meta.sequence       = sequence;
    return meta;
}

void GatewayHandlers::Register()
{
    auto* net = gb::NetworkManager::Instance();

    // 心跳：拿得到 Meta 才能按 user_unique_id 刷新会话活性；pong 直接秒回。
    net->ListenOption(gb::MT_Heartbeat_Ping,
        [this](const gb::SessionPtr& s, const gb::ReadBufferPtr& buf,
               gb::Meta& meta, int /*meta_size*/, int64_t /*data_size*/) {
            Ping ping;
            if (ping.ParsePartialFromZeroCopyStream(buf.get()))
                OnPing(s, meta, ping);
        },
        "Ping");

    net->Listen(gb::MT_Game_ClientMsg,
        [this](gb::SessionPtr s, ClientMessage m) { OnClientMessage(s, std::move(m)); },
        "ClientMessage");
    net->Listen(gb::MT_Game_ClientEcho,
        [this](gb::SessionPtr s, EchoMessage m) { OnGameEcho(s, std::move(m)); },
        "EchoMessage");
    net->Listen(gb::MT_Mail_Send,
        [this](gb::SessionPtr s, MailSend m) { OnMailSend(s, std::move(m)); },
        "MailSend");
    net->Listen(gb::MT_Chat_Message,
        [this](gb::SessionPtr s, ChatMessage m) { OnChatMessage(s, std::move(m)); },
        "ChatMessage");

    LOG_INFO("GatewayHandlers: 5 个监听已注册 (ping/client_msg/echo/mail/chat)");
}

void GatewayHandlers::Drop(const std::string& reason, uint64_t player_id)
{
    LOG_WARN("GatewayHandlers: drop player={} reason={}", player_id, reason);
    IncDropped(reason);
}

void GatewayHandlers::OnPing(const gb::SessionPtr& session, const gb::Meta& meta,
                             const Ping& ping)
{
    // 协议层 ping/pong：不查库、不查花名册，只回一个包 + 刷新活性。
    Pong pong = BuildPong(ping);
    gb::Meta reply;
    reply.mode           = gb::MsgMode::Msg;
    reply.user_unique_id = meta.user_unique_id;
    reply.type           = gb::MT_Heartbeat_Pong;
    gb::NetworkManager::Instance()->Send(session, reply, pong);
    if (deps_.sessions)
        deps_.sessions->Touch(meta.user_unique_id, NowMs());
    gb::metrics::Registry::Instance().Inc("gb_gateway_ping_total");
}

void GatewayHandlers::OnClientMessage(const gb::SessionPtr& session, ClientMessage msg)
{
    if (!deps_.sessions || !deps_.router || !deps_.links || !deps_.pending)
    {
        Drop("handlers not ready", msg.player_id());
        return;
    }
    const uint64_t pid = msg.player_id();
    if (pid == 0)
    {
        Drop("player_id required", pid);
        return;
    }

    if (const ClientSession* bound = deps_.sessions->Find(pid))
    {
        Forward(session, std::move(msg), *bound);
        return;
    }
    // 首包：查共享花名册，确认落点在本组后才绑定会话（gate 保留本地热玩家缓存）。
    QueryRouteAndBind(pid, session, std::move(msg));
}

void GatewayHandlers::QueryRouteAndBind(uint64_t player_id,
                                       const gb::SessionPtr& session,
                                       ClientMessage msg)
{
    RouteRequest req;
    req.set_player_id(player_id);
    std::string body;
    if (!req.SerializeToString(&body))
    {
        Drop("route request serialize failed", player_id);
        return;
    }
    const std::vector<uint8_t> data(body.begin(), body.end());
    gb::Meta meta = ForwardMeta(gb::MT_Route_Get, player_id, msg.sequence());

    NatsManager::Instance()->AsyncRequest("gb.player.route.get", meta, data,
        [this, player_id, session, msg = std::move(msg)](int err, std::vector<uint8_t> reply) {
            if (err != NatsError::OK)
            {
                Drop("route lookup failed", player_id);
                return;
            }
            RouteReply r;
            if (!r.ParseFromArray(reply.data(), static_cast<int>(reply.size())) || r.code() != 0)
            {
                Drop("route not found", player_id);
                return;
            }
            if (r.group() != deps_.group || !deps_.links->Has(r.game_instance()))
            {
                Drop("cross group route", player_id);
                return;
            }

            ClientSession cs;
            cs.player_id     = player_id;
            cs.group         = r.group();
            cs.game_instance = r.game_instance();
            cs.epoch         = r.epoch();
            cs.session       = session;
            cs.last_active_ms = NowMs();
            std::string bind_err;
            if (!deps_.sessions->Bind(cs, bind_err))
            {
                Drop(bind_err, player_id);
                return;
            }
            LOG_INFO("GatewayHandlers: bound player={} group={} game={} epoch={}",
                     player_id, r.group(), r.game_instance(), r.epoch());
            Forward(session, msg, cs);
        });
}

void GatewayHandlers::Forward(const gb::SessionPtr& session, ClientMessage msg,
                              const ClientSession& bound)
{
    const ForwardDecision d = deps_.router->Decide(gb::MT_Game_ClientMsg, true);
    if (!d.Accepted() || d.kind != ForwardKind::TcpGame)
    {
        Drop(d.reason, msg.player_id());
        return;
    }
    // 同组校验：链路表里没有这个 game 实例说明跨组了，直接拒绝。
    if (bound.group != deps_.group || !deps_.links->Has(bound.game_instance))
    {
        Drop("cross group session", msg.player_id());
        return;
    }
    if (!deps_.pending->Add(msg.sequence(), session, msg.sequence(), NowMs()))
    {
        Drop("pending add failed", msg.player_id());
        return;
    }
    const gb::Meta meta = ForwardMeta(gb::MT_Game_ClientMsg, msg.player_id(), msg.sequence());
    if (!deps_.links->Send(bound.game_instance, meta, msg))
    {
        PendingReply discarded;
        deps_.pending->Take(msg.sequence(), discarded);   // 回滚等待项
        Drop("game link unavailable", msg.player_id());
        return;
    }
    deps_.sessions->Touch(msg.player_id(), NowMs());
    gb::metrics::Registry::Instance().Inc("gb_gateway_forward_total",
                                          {{"target", ForwardKindName(d.kind)}});
}

void GatewayHandlers::OnGameEcho(const gb::SessionPtr& /*game_link*/, EchoMessage echo)
{
    if (!deps_.pending)
        return;
    PendingReply pr;
    if (!deps_.pending->Take(echo.sequence(), pr))
    {
        IncDropped("no pending client");
        return;
    }
    const gb::Meta meta = ForwardMeta(gb::MT_Game_ClientEcho, echo.player_id(),
                                       echo.sequence());
    gb::NetworkManager::Instance()->Send(pr.client, meta, echo);
    gb::metrics::Registry::Instance().Inc("gb_gateway_echo_total");
}

void GatewayHandlers::OnMailSend(const gb::SessionPtr& /*session*/, MailSend msg)
{
    const ForwardDecision d = deps_.router->Decide(gb::MT_Mail_Send, false);
    if (!d.Accepted() || d.kind != ForwardKind::Nats)
    {
        Drop(d.reason, 0);
        return;
    }
    NatsManager::Instance()->Publish(d.subject, ForwardMeta(gb::MT_Mail_Send, 0, 0), msg);
    gb::metrics::Registry::Instance().Inc("gb_gateway_forward_total",
                                          {{"target", ForwardKindName(d.kind)}});
}

void GatewayHandlers::OnChatMessage(const gb::SessionPtr& /*session*/, ChatMessage msg)
{
    const ForwardDecision d = deps_.router->Decide(gb::MT_Chat_Message, false);
    if (!d.Accepted() || d.kind != ForwardKind::Nats)
    {
        Drop(d.reason, 0);
        return;
    }
    NatsManager::Instance()->Publish(d.subject, ForwardMeta(gb::MT_Chat_Message, 0, 0), msg);
    gb::metrics::Registry::Instance().Inc("gb_gateway_forward_total",
                                          {{"target", ForwardKindName(d.kind)}});
}

} // namespace gb::gateway
