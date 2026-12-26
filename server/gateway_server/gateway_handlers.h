#pragma once
// ============================================================================
// server/gateway_server/gateway_handlers.h — gate 消息适配层（薄）
//
// 只做：注册监听 → 查会话/路由决策 → 交给 SessionTable / GameLinkManager /
//       NatsManager 执行。业务规则在 gateway_route / gateway_state 里。
//
// 心跳用 ListenOption 拿到 Meta（拿得到 user_unique_id 才能刷新会话活性），
// 回 pong 只做一次 Send，不查库、不查花名册，走最轻量路径。
// ============================================================================
#include "game_link_manager.h"
#include "gateway_route.h"
#include "gateway_state.h"

#include "network/io/message_meta.h"
#include "network/io/session.h"
#include "network/router/message_catalog.h"

#include <cstdint>
#include <memory>

class Ping;
class Pong;
class ClientMessage;
class EchoMessage;
class MailSend;
class ChatMessage;

namespace gb::gateway
{

class GatewayHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<SessionTable>     sessions;
        std::shared_ptr<PendingReplyTable> pending;
        std::shared_ptr<ForwardRouter>     router;
        std::shared_ptr<GameLinkManager>   links;
        std::shared_ptr<gb::net::MessageCatalog> catalog;
        HeartbeatPolicy                   heartbeat;
        int                               group{0};
    };

    explicit GatewayHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

    /// 纯函数：pong 回包与转发用 Meta，便于单测。
    static Pong BuildPong(const Ping& ping);
    static gb::Meta ForwardMeta(uint32_t type, uint64_t player_id, uint64_t sequence);

private:
    void OnPing(const gb::SessionPtr& session, const gb::Meta& meta, const Ping& ping);
    void OnClientMessage(const gb::SessionPtr& session, ClientMessage msg);
    void OnGameEcho(const gb::SessionPtr& session, EchoMessage echo);
    void OnMailSend(const gb::SessionPtr& session, MailSend msg);
    void OnChatMessage(const gb::SessionPtr& session, ChatMessage msg);

    /// 首包未绑定：向 db 查花名册，确认玩家落在本组后才绑定并转发。
    void QueryRouteAndBind(uint64_t player_id, const gb::SessionPtr& session,
                           ClientMessage msg);
    /// 已绑定：路由决策 → 同组校验 → 登记等待表 → 走 TCP 专线。
    void Forward(const gb::SessionPtr& session, ClientMessage msg,
                 const ClientSession& bound);
    void Drop(const std::string& reason, uint64_t player_id);

    Deps deps_;
};

} // namespace gb::gateway
