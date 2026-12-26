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
    auto* net = gb::NetworkManager::Instance();
    net->Listen(
        gb::MT_Game_ClientMsg,
        [this](const gb::Meta& meta, gb::SessionPtr session, ClientMessage msg) {
            OnClientMessage(meta, session, msg);
        },
        "ClientMessage");
    net->Listen(
        gb::MT_Game_PlayerOffline,
        [this](const gb::Meta& meta, gb::SessionPtr session, PlayerOfflineNotify msg) {
            OnPlayerOffline(meta, session, msg);
        },
        "PlayerOfflineNotify");
    LOG_INFO("GameTcpHandlers: listening types={} (client_msg) / {} (player_offline)",
             static_cast<uint32_t>(gb::MT_Game_ClientMsg),
             static_cast<uint32_t>(gb::MT_Game_PlayerOffline));
}

void GameTcpHandlers::OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                      const ClientMessage& msg)
{
    const auto type = static_cast<uint32_t>(gb::MT_Game_ClientMsg);
    if (deps_.catalog && deps_.catalog->IsBlacklisted(type))
    {
        gb::metrics::Registry::Instance().Inc("gb_game_client_msg_dropped_total",
                                              {{"reason", "blacklisted"}});
        return;
    }
    // 玩家表按玩家分片：消息头路由键必须与消息体玩家一致，否则可能落错分片。
    if (meta.user_unique_id != msg.player_id())
    {
        LOG_WARN("GameTcpHandlers: player id mismatch meta={} body={}",
                 meta.user_unique_id, msg.player_id());
        gb::metrics::Registry::Instance().Inc("gb_game_client_msg_dropped_total",
                                              {{"reason", "player_id_mismatch"}});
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
    gb::Meta    reply_meta;
    reply_meta.mode           = gb::MsgMode::Msg;
    reply_meta.user_unique_id = msg.player_id();
    reply_meta.type           = gb::MT_Game_ClientEcho;
    gb::NetworkManager::Instance()->Send(session, reply_meta, echo);
    gb::metrics::Registry::Instance().Inc("gb_game_client_msg_total");
}

void GameTcpHandlers::OnPlayerOffline(const gb::Meta& meta,
                                      const gb::SessionPtr& /*session*/,
                                      const PlayerOfflineNotify& msg)
{
    const uint64_t pid = msg.player_id();
    if (pid == 0 || meta.user_unique_id != pid)
    {
        LOG_WARN("GameTcpHandlers: offline player id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        gb::metrics::Registry::Instance().Inc("gb_game_player_offline_total",
                                              {{"result", "id_mismatch"}});
        return;
    }
    if ((deps_.group > 0 && msg.group() != 0 && msg.group() != deps_.group) ||
        (deps_.instance > 0 && msg.game_instance() != 0 &&
         msg.game_instance() != deps_.instance))
    {
        LOG_WARN("GameTcpHandlers: offline target mismatch player={} group={} game={} "
                 "(local group={} game={})",
                 pid, msg.group(), msg.game_instance(), deps_.group, deps_.instance);
        gb::metrics::Registry::Instance().Inc("gb_game_player_offline_total",
                                              {{"result", "target_mismatch"}});
        return;
    }
    if (!deps_.players)
        return;

    const OfflineOutcome outcome = RemovePlayerOnOffline(*deps_.players, pid, msg.epoch());
    switch (outcome)
    {
        case OfflineOutcome::Removed:
            gb::metrics::Registry::Instance().Inc("gb_game_player_offline_total",
                                                  {{"result", "removed"}});
            LOG_INFO("GameTcpHandlers: player offline player={} group={} game={} gate={} "
                     "epoch={} reason={} removed",
                     pid, msg.group(), msg.game_instance(), msg.gate_instance(),
                     msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::StaleEpoch:
            gb::metrics::Registry::Instance().Inc("gb_game_player_offline_total",
                                                  {{"result", "stale_epoch"}});
            LOG_WARN("GameTcpHandlers: stale offline ignored player={} notify_epoch={} "
                     "reason={}",
                     pid, msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::NotFound:
            gb::metrics::Registry::Instance().Inc("gb_game_player_offline_total",
                                                  {{"result", "not_found"}});
            LOG_DEBUG("GameTcpHandlers: offline ignored player={} (not in this game)",
                      pid);
            break;
    }
}

} // namespace gb::game
