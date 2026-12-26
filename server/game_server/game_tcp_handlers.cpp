#include "game_tcp_handlers.h"

#include "game_protocol.h"
#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "observability/metrics.h"

namespace gb::game
{

void GameTcpHandlers::Register()
{
    // MakeNetHandler 要求 protobuf 参数为值类型，SessionPtr 为 shared_ptr 值类型。
    gb::NetworkManager::Instance()->Listen(
        gb::MT_Game_ClientMsg,
        [this](gb::SessionPtr session, ClientMessage msg) {
            OnClientMessage(session, msg);
        },
        "ClientMessage");
    LOG_INFO("GameTcpHandlers: listening type={}",
             static_cast<uint32_t>(gb::MT_Game_ClientMsg));
}

void GameTcpHandlers::OnClientMessage(const gb::SessionPtr& session, const ClientMessage& msg)
{
    const auto type = static_cast<uint32_t>(gb::MT_Game_ClientMsg);
    if (deps_.catalog && deps_.catalog->IsBlacklisted(type))
    {
        gb::metrics::Registry::Instance().Inc("gb_game_client_msg_dropped_total",
                                              {{"reason", "blacklisted"}});
        return;
    }
    if (!deps_.players || !deps_.players->IsBound(msg.player_id()))
    {
        // 玩家没在本 game 加载过（或落点已迁移），拒绝转发，避免幽灵消息。
        LOG_WARN("GameTcpHandlers: unbound player={} seq={}",
                 msg.player_id(), msg.sequence());
        gb::metrics::Registry::Instance().Inc("gb_game_client_msg_dropped_total",
                                              {{"reason", "unbound_player"}});
        return;
    }

    EchoMessage echo = BuildEcho(msg);
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.user_unique_id = msg.player_id();
    meta.type           = gb::MT_Game_ClientEcho;
    gb::NetworkManager::Instance()->Send(session, meta, echo);
    gb::metrics::Registry::Instance().Inc("gb_game_client_msg_total");
}

} // namespace gb::game
