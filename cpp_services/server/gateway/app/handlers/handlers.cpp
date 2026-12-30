module;
#include <source_location>
#include "protobuf/msg.pb.h"
#include <utility>
#include <vector>

#include <string>
#include <functional>
#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <mutex>
module gb.server.gateway.app;
import gb.base.log;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.worker;
import gb.server.gateway.core;
namespace gb::gateway
{

namespace
{
constexpr int64_t kPendingTtlMs = 30000;

void IncDropped(gb::metrics::GatewayMetrics& metrics, const std::string& reason)
{
    metrics.OnDropped(reason);
}

/// 会话是 IO 对象，踢线关闭统一投递到它自己的 io_context 执行，避免跨线程操作 socket。
void CloseSessionAsync(const gb::SessionPtr& session)
{
    if (!session || session->is_closed())
        return;
    asio::post(session->ioservice(), [session]() { session->ShutDown(); });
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
        [this](const gb::Meta& meta, gb::SessionPtr s, ClientMessage m) {
            OnClientMessage(meta, s, std::move(m));
        },
        "ClientMessage");
    net->Listen(gb::MT_Game_ClientEcho,
        [this](const gb::Meta& meta, gb::SessionPtr from_game, EchoMessage m) {
            OnGameEcho(meta, from_game, std::move(m));
        },
        "EchoMessage");
    net->Listen(gb::MT_Game_EnterScene,
        [this](const gb::Meta& meta, gb::SessionPtr s, EnterSceneReq m) {
            OnEnterScene(meta, s, std::move(m));
        },
        "EnterSceneReq");
    net->Listen(gb::MT_Game_EnterSceneResp,
        [this](const gb::Meta& meta, gb::SessionPtr from_game, EnterSceneResp m) {
            OnGameEnterSceneResp(meta, from_game, std::move(m));
        },
        "EnterSceneResp");
    net->Listen(gb::MT_Game_PlayerDataGet,
        [this](const gb::Meta& meta, gb::SessionPtr s, PlayerDataGetReq m) {
            OnPlayerDataGet(meta, s, std::move(m));
        },
        "PlayerDataGetReq");
    net->Listen(gb::MT_Game_PlayerDataGetResp,
        [this](const gb::Meta& meta, gb::SessionPtr from_game, PlayerDataGetResp m) {
            OnGamePlayerDataGetResp(meta, from_game, std::move(m));
        },
        "PlayerDataGetResp");
    net->Listen(gb::MT_Game_PlayerDataSet,
        [this](const gb::Meta& meta, gb::SessionPtr s, PlayerDataSetReq m) {
            OnPlayerDataSet(meta, s, std::move(m));
        },
        "PlayerDataSetReq");
    net->Listen(gb::MT_Game_PlayerDataSetResp,
        [this](const gb::Meta& meta, gb::SessionPtr from_game, PlayerDataSetResp m) {
            OnGamePlayerDataSetResp(meta, from_game, std::move(m));
        },
        "PlayerDataSetResp");
    net->Listen(gb::MT_Mail_Send,
        [this](gb::SessionPtr s, MailSend m) { OnMailSend(s, std::move(m)); },
        "MailSend");
    net->Listen(gb::MT_Chat_Message,
        [this](gb::SessionPtr s, ChatMessage m) { OnChatMessage(s, std::move(m)); },
        "ChatMessage");

    gb::log::Info(std::source_location::current(), "GatewayHandlers: 11 个监听已注册 (ping/client_msg/echo/enter_scene/enter_scene_resp/player_data_get/player_data_get_resp/player_data_set/player_data_set_resp/mail/chat)");
}

void GatewayHandlers::Drop(const std::string& reason, uint64_t player_id)
{
    gb::log::Warn(std::source_location::current(), "GatewayHandlers: drop player={} reason={}", player_id, reason);
    IncDropped(metrics_, reason);
}

void GatewayHandlers::OnPing(const gb::SessionPtr& session, const gb::Meta& meta,
                             const Ping& ping)
{
    if (meta.user_unique_id == 0)
    {
        IncDropped(metrics_, "player_id required");
        return;
    }
    // 协议层 ping/pong：不查库、不查花名册，只回一个包 + 刷新活性。
    Pong pong = BuildPong(ping);
    gb::Meta reply;
    reply.mode           = gb::MsgMode::Msg;
    reply.user_unique_id = meta.user_unique_id;
    reply.type           = gb::MT_Heartbeat_Pong;
    gb::NetworkManager::Instance()->Send(session, reply, pong);
    // 只有该玩家当前绑定连接的 ping 才能续命：陌生连接不能替别人刷新活跃。
    if (deps_.sessions)
    {
        if (const ClientSession* bound = deps_.sessions->Find(meta.user_unique_id);
            bound && bound->session == session)
            deps_.sessions->Touch(meta.user_unique_id, NowMs());
    }
    metrics_.OnPing();
}

void GatewayHandlers::OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                      ClientMessage msg)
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
    // 会话状态按玩家分片：消息头的路由键必须与消息体玩家一致，否则会读错分片。
    if (meta.user_unique_id != pid)
    {
        Drop("player id mismatch", pid);
        return;
    }

    // 只有绑定连接本身才直接复用现有会话；其它连接（新登录顶号、伪造连接）
    // 一律重走 token 校验与重新绑定，不能凭旧绑定转发。
    if (const ClientSession* bound = deps_.sessions->Find(pid);
        bound && bound->session == session)
    {
        if (!IsSessionAuthorized(session, *bound, msg.token()))
            return;
        Forward(session, std::move(msg), *bound);
        return;
    }
    // 首包/重登：先向 db 校验 token，再查共享花名册，确认落点在本组后才绑定会话。
    QueryRouteAndBind(pid, session, msg.token(), std::move(msg));
}

void GatewayHandlers::QueryRouteAndBind(uint64_t player_id,
                                       const gb::SessionPtr& session,
                                       std::string token,
                                       ClientMessage msg)
{
    QueryRouteAndBindFor(player_id, session, std::move(token), msg.sequence(),
        [this, session, msg = std::move(msg)](const ClientSession& cs) {
            Forward(session, msg, cs);
        });
}

bool GatewayHandlers::IsSessionAuthorized(const gb::SessionPtr& session,
                                          const ClientSession& bound,
                                          const std::string& token)
{
    if (!session || bound.session != session)
    {
        Drop("session mismatch", bound.player_id);
        return false;
    }
    if (!gb::security::ConstantTimeEquals(bound.token, token))
    {
        Drop("token mismatch", bound.player_id);
        return false;
    }
    return true;
}

void GatewayHandlers::QueryRouteAndBindFor(uint64_t player_id,
                                          const gb::SessionPtr& session,
                                          std::string token,
                                          uint64_t sequence,
                                          std::function<void(const ClientSession&)> on_bound)
{
    if (token.empty())
    {
        Drop("missing token", player_id);
        return;
    }
    // ① 先向 db 校验 token：格式、Redis 会话、顶号/登出/过期 + token 归属 player_id。
    SessionVerifyReq vreq;
    vreq.set_token(token);
    vreq.set_player_id(player_id);
    std::string vbody;
    if (!vreq.SerializeToString(&vbody))
    {
        Drop("verify request serialize failed", player_id);
        return;
    }
    const std::vector<uint8_t> vdata(vbody.begin(), vbody.end());
    const gb::Meta vmeta = ForwardMeta(gb::MT_Session_Verify, player_id, sequence);

    NatsManager::Instance()->AsyncRequest(nats::Any("db", "req"), vmeta, vdata,
        [this, player_id, session, token = std::move(token), sequence,
         on_bound = std::move(on_bound)](int err, std::vector<uint8_t> vreply) mutable {
            SessionVerifyResp vr;
            if (err != NatsError::OK ||
                !vr.ParseFromArray(vreply.data(), static_cast<int>(vreply.size())) ||
                vr.code() != 0 || vr.player_id() != player_id)
            {
                gb::log::Warn(std::source_location::current(),
                              "GatewayHandlers: session verify failed player={} code={} err={}",
                              player_id, vr.code(), err);
                Drop("auth failed", player_id);
                CloseSessionAsync(session);
                return;
            }

            // ② 校验通过：查共享花名册，确认落点在本组后才绑定会话。
            RouteRequest req;
            req.set_player_id(player_id);
            std::string body;
            if (!req.SerializeToString(&body))
            {
                Drop("route request serialize failed", player_id);
                return;
            }
            const std::vector<uint8_t> data(body.begin(), body.end());
            gb::Meta rmeta = ForwardMeta(gb::MT_Route_Get, player_id, sequence);
            NatsManager::Instance()->AsyncRequest(nats::Any("db", "req"), rmeta, data,
                [this, player_id, session, token = std::move(token),
                 on_bound = std::move(on_bound)](int rerr, std::vector<uint8_t> reply) mutable {
                    if (rerr != NatsError::OK)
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

                    // 顶号：已有同分片旧连接绑定时，绑定新会话并踢掉旧连接。
                    gb::SessionPtr old_session;
                    if (const ClientSession* old = deps_.sessions->Find(player_id);
                        old && old->session && old->session != session)
                        old_session = old->session;

                    ClientSession cs;
                    cs.player_id      = player_id;
                    cs.group          = r.group();
                    cs.game_instance  = r.game_instance();
                    cs.epoch          = r.epoch();
                    cs.session        = session;
                    cs.token          = std::move(token);
                    cs.last_active_ms = NowMs();
                    std::string bind_err;
                    if (!deps_.sessions->Bind(cs, bind_err))
                    {
                        Drop(bind_err, player_id);
                        return;
                    }
                    if (deps_.directory)
                        deps_.directory->Bind(player_id, session.get(), deps_.shard_index + 1);
                    if (old_session)
                    {
                        gb::log::Info(std::source_location::current(),
                                      "GatewayHandlers: kick old session player={} reason=relogin",
                                      player_id);
                        CloseSessionAsync(old_session);
                    }
                    gb::log::Info(std::source_location::current(),
                                  "GatewayHandlers: bound player={} group={} game={} epoch={}",
                                  player_id, r.group(), r.game_instance(), r.epoch());
                    const ClientSession& bound = *deps_.sessions->Find(player_id);
                    on_bound(bound);
                });
        });
}

void GatewayHandlers::OnSessionClosed(const gb::SessionPtr& session)
{
    if (!deps_.sessions || !session)
        return;
    ClientSession removed;
    if (!deps_.sessions->TakeBySession(session, removed))
        return; // 已被顶号/心跳踢线移除，或从未绑定过玩家
    NotifyOffline(removed, "connection_closed");
}

void GatewayHandlers::NotifyOffline(const ClientSession& cs, const std::string& reason)
{
    if (cs.player_id == 0)
        return;
    if (deps_.directory && cs.session)
        deps_.directory->UnbindBySession(cs.session.get());

    PlayerOfflineNotify notify;
    notify.set_player_id(cs.player_id);
    notify.set_group(cs.group);
    notify.set_game_instance(cs.game_instance);
    notify.set_gate_instance(deps_.gate_instance);
    notify.set_epoch(cs.epoch);
    notify.set_reason(reason);

    // ① game：走与客户端消息同一条同组 TCP 专线，按 meta.user_unique_id 落到同一分片。
    bool game_sent = false;
    if (deps_.links)
    {
        gb::Meta meta;
        meta.mode           = gb::MsgMode::Msg;
        meta.user_unique_id = cs.player_id;
        meta.type           = static_cast<uint32_t>(gb::MT_Game_PlayerOffline);
        game_sent = deps_.links->Send(cs.game_instance, meta, notify);
    }
    metrics_.OnOfflineNotify("game", game_sent ? "sent" : "link_unavailable");

    // ② scene：网关不维护玩家场景归属，发同组广播；同组 scene 实例只清理实际托管该玩家的分片。
    bool scene_published = false;
    if (deps_.group > 0)
    {
        const std::string subject = gb::nats::ScenePlayerOfflineSubject(deps_.group);
        if (!subject.empty())
        {
            gb::Meta meta;
            meta.mode           = gb::MsgMode::Msg;
            meta.user_unique_id = cs.player_id;
            meta.type           = static_cast<uint32_t>(gb::MT_Scene_PlayerOffline);
            NatsManager::Instance()->Publish(subject, meta, notify);
            scene_published = true;
        }
    }
    metrics_.OnOfflineNotify("scene", scene_published ? "published" : "skipped");

    // ③ db：删除玩家花名册路由（<cluster>:player_route:<player_id>）。带本次会话 epoch，
    // db 侧只在库里仍是同一 epoch 时才删，避免延迟/重复的下线通知误删重登后的新路由。
    // 用发布（不等回包）：清理是异步尽力而为，丢了还有长 TTL 兜底，不能拖慢下线路径。
    bool route_published = false;
    if (auto* nats = NatsManager::Instance(); nats && nats->IsConnected())
    {
        RouteRequest rreq;
        rreq.set_player_id(cs.player_id);
        rreq.set_epoch(cs.epoch);
        gb::Meta rmeta;
        rmeta.mode           = gb::MsgMode::Msg;
        rmeta.user_unique_id = cs.player_id;
        rmeta.type           = static_cast<uint32_t>(gb::MT_Route_Del);
        nats->Publish(nats::Any("db", "req"), rmeta, rreq);
        route_published = true;
    }
    metrics_.OnOfflineNotify("db", route_published ? "published" : "skipped");

    gb::log::Info(std::source_location::current(), "GatewayHandlers: offline notify player={} group={} game={} epoch={} reason={} "
             "game_sent={} scene_published={} route_published={}",
             cs.player_id, cs.group, cs.game_instance, cs.epoch, reason, game_sent,
             scene_published, route_published);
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
    if (!deps_.pending->Add(msg.player_id(), msg.sequence(), session, msg.sequence(),
                            bound.game_instance, NowMs()))
    {
        Drop("pending add failed", msg.player_id());
        return;
    }
    const gb::Meta meta = ForwardMeta(gb::MT_Game_ClientMsg, msg.player_id(), msg.sequence());
    if (!deps_.links->Send(bound.game_instance, meta, msg))
    {
        PendingReply discarded;
        deps_.pending->Take(msg.player_id(), msg.sequence(), discarded); // 回滚等待项
        Drop("game link unavailable", msg.player_id());
        return;
    }
    deps_.sessions->Touch(msg.player_id(), NowMs());
    metrics_.OnForward(ForwardKindName(d.kind));
}

void GatewayHandlers::OnGameEcho(const gb::Meta& meta, const gb::SessionPtr& from_game,
                                 EchoMessage echo)
{
    if (meta.user_unique_id != echo.player_id())
    {
        IncDropped(metrics_, "player id mismatch");
        return;
    }
    if (!deps_.pending || !deps_.links)
        return;
    PendingReply pr;
    if (!deps_.pending->Take(echo.player_id(), echo.sequence(), pr))
    {
        IncDropped(metrics_, "no pending client");
        return;
    }
    // 回包必须来自该玩家绑定的那条 game 专线：地址横跳/旧连接迟到回包一律丢弃，
    // 不把别的 game 的响应错投给客户端。
    const int from_instance = deps_.links->InstanceOfSession(from_game);
    if (from_instance != pr.game_instance)
    {
        gb::log::Warn(std::source_location::current(), "GatewayHandlers: echo game mismatch player={} expect_game={} from_game={}",
                 echo.player_id(), pr.game_instance, from_instance);
        IncDropped(metrics_, "game instance mismatch");
        return;
    }
    const gb::Meta reply_meta = ForwardMeta(gb::MT_Game_ClientEcho, echo.player_id(),
                                             echo.sequence());
    gb::NetworkManager::Instance()->Send(pr.client, reply_meta, echo);
    metrics_.OnEcho();
}

void GatewayHandlers::OnMailSend(const gb::SessionPtr& session, MailSend msg)
{
    // 旁路消息不携带 player_id：必须先通过业务消息完成 token 校验并绑定会话。
    if (!deps_.sessions || !deps_.sessions->FindBySession(session))
    {
        Drop("unauthenticated session", 0);
        return;
    }
    const ForwardDecision d = deps_.router->Decide(gb::MT_Mail_Send, false);
    if (!d.Accepted() || d.kind != ForwardKind::Nats)
    {
        Drop(d.reason, 0);
        return;
    }
    NatsManager::Instance()->Publish(d.subject, ForwardMeta(gb::MT_Mail_Send, 0, 0), msg);
    metrics_.OnForward(ForwardKindName(d.kind));
}

void GatewayHandlers::OnChatMessage(const gb::SessionPtr& session, ChatMessage msg)
{
    if (!deps_.sessions || !deps_.sessions->FindBySession(session))
    {
        Drop("unauthenticated session", 0);
        return;
    }
    const ForwardDecision d = deps_.router->Decide(gb::MT_Chat_Message, false);
    if (!d.Accepted() || d.kind != ForwardKind::Nats)
    {
        Drop(d.reason, 0);
        return;
    }
    NatsManager::Instance()->Publish(d.subject, ForwardMeta(gb::MT_Chat_Message, 0, 0), msg);
    metrics_.OnForward(ForwardKindName(d.kind));
}

void GatewayHandlers::OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session,
                                   EnterSceneReq msg)
{
    if (!deps_.sessions || !deps_.router || !deps_.links || !deps_.pending)
    {
        Drop("handlers not ready", msg.player_id());
        return;
    }
    const uint64_t pid = msg.player_id();
    if (pid == 0 || meta.user_unique_id != pid)
    {
        Drop("player id mismatch", pid);
        return;
    }
    if (const ClientSession* bound = deps_.sessions->Find(pid);
        bound && bound->session == session)
    {
        if (!IsSessionAuthorized(session, *bound, msg.token()))
            return;
        ForwardEnterScene(session, std::move(msg), *bound);
        return;
    }
    // 与客户端消息共用首包/重登绑定流程：token 校验 + 确认落点在本组后才转发给同组 game。
    QueryRouteAndBindFor(pid, session, msg.token(), msg.sequence(),
        [this, session, msg = std::move(msg)](const ClientSession& cs) {
            ForwardEnterScene(session, msg, cs);
        });
}

void GatewayHandlers::ForwardEnterScene(const gb::SessionPtr& session, EnterSceneReq msg,
                                        const ClientSession& bound)
{
    const ForwardDecision d = deps_.router->Decide(gb::MT_Game_EnterScene, true);
    if (!d.Accepted() || d.kind != ForwardKind::TcpGame)
    {
        Drop(d.reason, msg.player_id());
        return;
    }
    if (bound.group != deps_.group || !deps_.links->Has(bound.game_instance))
    {
        Drop("cross group session", msg.player_id());
        return;
    }
    if (!deps_.pending->Add(msg.player_id(), msg.sequence(), session, msg.sequence(),
                            bound.game_instance, NowMs()))
    {
        Drop("pending add failed", msg.player_id());
        return;
    }
    const gb::Meta meta = ForwardMeta(gb::MT_Game_EnterScene, msg.player_id(),
                                      msg.sequence());
    if (!deps_.links->Send(bound.game_instance, meta, msg))
    {
        PendingReply discarded;
        deps_.pending->Take(msg.player_id(), msg.sequence(), discarded);
        Drop("game link unavailable", msg.player_id());
        return;
    }
    deps_.sessions->Touch(msg.player_id(), NowMs());
    metrics_.OnForward(ForwardKindName(d.kind));
}

void GatewayHandlers::OnGameEnterSceneResp(const gb::Meta& meta,
                                           const gb::SessionPtr& from_game,
                                           EnterSceneResp resp)
{
    if (meta.user_unique_id != resp.player_id())
    {
        IncDropped(metrics_, "player id mismatch");
        return;
    }
    if (!deps_.pending || !deps_.links)
        return;
    PendingReply pr;
    if (!deps_.pending->Take(resp.player_id(), resp.sequence(), pr))
    {
        IncDropped(metrics_, "no pending client");
        return;
    }
    const int from_instance = deps_.links->InstanceOfSession(from_game);
    if (from_instance != pr.game_instance)
    {
        gb::log::Warn(std::source_location::current(), "GatewayHandlers: enter_scene game mismatch player={} expect_game={} from_game={}",
                 resp.player_id(), pr.game_instance, from_instance);
        IncDropped(metrics_, "game instance mismatch");
        return;
    }
    const gb::Meta reply_meta = ForwardMeta(gb::MT_Game_EnterSceneResp, resp.player_id(),
                                             resp.sequence());
    gb::NetworkManager::Instance()->Send(pr.client, reply_meta, resp);
    metrics_.OnEcho();
}

template <typename Msg>
void GatewayHandlers::ForwardToGame(uint32_t type, const gb::SessionPtr& session, Msg msg,
                                    const ClientSession& bound)
{
    const ForwardDecision d = deps_.router->Decide(type, true);
    if (!d.Accepted() || d.kind != ForwardKind::TcpGame)
    {
        Drop(d.reason, msg.player_id());
        return;
    }
    if (bound.group != deps_.group || !deps_.links->Has(bound.game_instance))
    {
        Drop("cross group session", msg.player_id());
        return;
    }
    const uint64_t pid = msg.player_id();
    const uint64_t seq = msg.sequence();
    if (!deps_.pending->Add(pid, seq, session, seq, bound.game_instance, NowMs()))
    {
        Drop("pending add failed", pid);
        return;
    }
    const gb::Meta meta = ForwardMeta(type, pid, seq);
    if (!deps_.links->Send(bound.game_instance, meta, msg))
    {
        PendingReply discarded;
        deps_.pending->Take(pid, seq, discarded);
        Drop("game link unavailable", pid);
        return;
    }
    deps_.sessions->Touch(pid, NowMs());
    metrics_.OnForward(ForwardKindName(d.kind));
}

template <typename Resp>
void GatewayHandlers::SendGameReply(uint32_t type, const gb::Meta& meta,
                                    const gb::SessionPtr& from_game, Resp resp)
{
    if (meta.user_unique_id != resp.player_id())
    {
        IncDropped(metrics_, "player id mismatch");
        return;
    }
    if (!deps_.pending || !deps_.links)
        return;
    PendingReply pr;
    if (!deps_.pending->Take(resp.player_id(), resp.sequence(), pr))
    {
        IncDropped(metrics_, "no pending client");
        return;
    }
    const int from_instance = deps_.links->InstanceOfSession(from_game);
    if (from_instance != pr.game_instance)
    {
        gb::log::Warn(std::source_location::current(), "GatewayHandlers: reply game mismatch player={} expect_game={} from_game={}",
                 resp.player_id(), pr.game_instance, from_instance);
        IncDropped(metrics_, "game instance mismatch");
        return;
    }
    const gb::Meta reply_meta = ForwardMeta(type, resp.player_id(), resp.sequence());
    gb::NetworkManager::Instance()->Send(pr.client, reply_meta, resp);
    metrics_.OnEcho();
}

void GatewayHandlers::OnPlayerDataGet(const gb::Meta& meta, const gb::SessionPtr& session,
                                      PlayerDataGetReq msg)
{
    if (!deps_.sessions || !deps_.router || !deps_.links || !deps_.pending)
    {
        Drop("handlers not ready", msg.player_id());
        return;
    }
    const uint64_t pid = msg.player_id();
    if (pid == 0 || meta.user_unique_id != pid)
    {
        Drop("player id mismatch", pid);
        return;
    }
    if (const ClientSession* bound = deps_.sessions->Find(pid);
        bound && bound->session == session)
    {
        if (!IsSessionAuthorized(session, *bound, msg.token()))
            return;
        ForwardToGame(gb::MT_Game_PlayerDataGet, session, std::move(msg), *bound);
        return;
    }
    QueryRouteAndBindFor(pid, session, msg.token(), msg.sequence(),
        [this, session, msg = std::move(msg)](const ClientSession& cs) {
            ForwardToGame(gb::MT_Game_PlayerDataGet, session, msg, cs);
        });
}

void GatewayHandlers::OnGamePlayerDataGetResp(const gb::Meta& meta,
                                              const gb::SessionPtr& from_game,
                                              PlayerDataGetResp resp)
{
    SendGameReply(gb::MT_Game_PlayerDataGetResp, meta, from_game, std::move(resp));
}

void GatewayHandlers::OnPlayerDataSet(const gb::Meta& meta, const gb::SessionPtr& session,
                                      PlayerDataSetReq msg)
{
    if (!deps_.sessions || !deps_.router || !deps_.links || !deps_.pending)
    {
        Drop("handlers not ready", msg.player_id());
        return;
    }
    const uint64_t pid = msg.player_id();
    if (pid == 0 || meta.user_unique_id != pid)
    {
        Drop("player id mismatch", pid);
        return;
    }
    if (const ClientSession* bound = deps_.sessions->Find(pid);
        bound && bound->session == session)
    {
        if (!IsSessionAuthorized(session, *bound, msg.token()))
            return;
        ForwardToGame(gb::MT_Game_PlayerDataSet, session, std::move(msg), *bound);
        return;
    }
    QueryRouteAndBindFor(pid, session, msg.token(), msg.sequence(),
        [this, session, msg = std::move(msg)](const ClientSession& cs) {
            ForwardToGame(gb::MT_Game_PlayerDataSet, session, msg, cs);
        });
}

void GatewayHandlers::OnGamePlayerDataSetResp(const gb::Meta& meta,
                                              const gb::SessionPtr& from_game,
                                              PlayerDataSetResp resp)
{
    SendGameReply(gb::MT_Game_PlayerDataSetResp, meta, from_game, std::move(resp));
}

} // namespace gb::gateway
