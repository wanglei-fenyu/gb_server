#include "game_tcp_handlers.h"

#include "game_protocol.h"
#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "middleware/etcd/slice_directory.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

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
    net->Listen(
        gb::MT_Game_EnterScene,
        [this](const gb::Meta& meta, gb::SessionPtr session, EnterSceneReq msg) {
            OnEnterScene(meta, session, msg);
        },
        "EnterSceneReq");
    LOG_INFO("GameTcpHandlers: listening types={} (client_msg) / {} (player_offline) / {} (enter_scene)",
             static_cast<uint32_t>(gb::MT_Game_ClientMsg),
             static_cast<uint32_t>(gb::MT_Game_PlayerOffline),
             static_cast<uint32_t>(gb::MT_Game_EnterScene));
}

void GameTcpHandlers::OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                      const ClientMessage& msg)
{
    const auto type = static_cast<uint32_t>(gb::MT_Game_ClientMsg);
    if (deps_.catalog && deps_.catalog->IsBlacklisted(type))
    {
        metrics_.OnClientMessageDropped("blacklisted");
        return;
    }
    // 玩家表按玩家分片：消息头路由键必须与消息体玩家一致，否则可能落错分片。
    if (meta.user_unique_id != msg.player_id())
    {
        LOG_WARN("GameTcpHandlers: player id mismatch meta={} body={}",
                 meta.user_unique_id, msg.player_id());
        metrics_.OnClientMessageDropped("player_id_mismatch");
        return;
    }
    if (!deps_.players || !deps_.players->IsBound(msg.player_id()))
    {
        // 玩家没在本 game 加载过（或落点已迁移），拒绝转发，避免幽灵消息。
        LOG_WARN("GameTcpHandlers: unbound player={} seq={}",
                 msg.player_id(), msg.sequence());
        metrics_.OnClientMessageDropped("unbound_player");
        return;
    }

    EchoMessage echo = BuildEcho(msg);
    gb::Meta    reply_meta;
    reply_meta.mode           = gb::MsgMode::Msg;
    reply_meta.user_unique_id = msg.player_id();
    reply_meta.type           = gb::MT_Game_ClientEcho;
    gb::NetworkManager::Instance()->Send(session, reply_meta, echo);
    metrics_.OnClientMessageAccepted();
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
        metrics_.OnPlayerOffline("id_mismatch");
        return;
    }
    if ((deps_.group > 0 && msg.group() != 0 && msg.group() != deps_.group) ||
        (deps_.instance > 0 && msg.game_instance() != 0 &&
         msg.game_instance() != deps_.instance))
    {
        LOG_WARN("GameTcpHandlers: offline target mismatch player={} group={} game={} "
                 "(local group={} game={})",
                 pid, msg.group(), msg.game_instance(), deps_.group, deps_.instance);
        metrics_.OnPlayerOffline("target_mismatch");
        return;
    }
    if (!deps_.players)
        return;

    const OfflineOutcome outcome = RemovePlayerOnOffline(*deps_.players, pid, msg.epoch());
    switch (outcome)
    {
        case OfflineOutcome::Removed:
            metrics_.OnPlayerOffline("removed");
            LOG_INFO("GameTcpHandlers: player offline player={} group={} game={} gate={} "
                     "epoch={} reason={} removed",
                     pid, msg.group(), msg.game_instance(), msg.gate_instance(),
                     msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::StaleEpoch:
            metrics_.OnPlayerOffline("stale_epoch");
            LOG_WARN("GameTcpHandlers: stale offline ignored player={} notify_epoch={} "
                     "reason={}",
                     pid, msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::NotFound:
            metrics_.OnPlayerOffline("not_found");
            LOG_DEBUG("GameTcpHandlers: offline ignored player={} (not in this game)",
                      pid);
            break;
    }
}

void GameTcpHandlers::OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session,
                                   const EnterSceneReq& msg)
{
    const uint64_t pid       = msg.player_id();
    const uint64_t slice_id  = msg.slice_id();
    const uint64_t sequence  = msg.sequence();

    EnterSceneResp resp;
    resp.set_player_id(pid);
    resp.set_slice_id(slice_id);
    resp.set_sequence(sequence);
    resp.set_conv(0); // 0 表示 conv 由客户端自取，KcpListener 按首包 conv 建会话

    auto reply = [&](int code, std::string message, const char* metric_result) {
        resp.set_code(code);
        resp.set_message(std::move(message));
        gb::Meta out;
        out.mode           = gb::MsgMode::Msg;
        out.user_unique_id = pid;
        out.type           = static_cast<uint32_t>(gb::MT_Game_EnterSceneResp);
        out.sequence       = sequence;
        gb::NetworkManager::Instance()->Send(session, out, resp);
        metrics_.OnEnterScene(metric_result);
    };

    if (deps_.catalog && deps_.catalog->IsBlacklisted(static_cast<uint32_t>(gb::MT_Game_EnterScene)))
    {
        reply(1, "blacklisted", "blacklisted");
        return;
    }
    if (pid == 0 || meta.user_unique_id != pid)
    {
        LOG_WARN("GameTcpHandlers: enter_scene player id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        reply(2, "player_id_mismatch", "player_id_mismatch");
        return;
    }
    const GamePlayer* player = deps_.players ? deps_.players->Find(pid) : nullptr;
    if (!player)
    {
        LOG_WARN("GameTcpHandlers: enter_scene unbound player={}", pid);
        reply(3, "unbound_player", "unbound_player");
        return;
    }
    if (!gb::SliceId::IsValid(slice_id))
    {
        reply(4, "slice_id_required", "slice_id_required");
        return;
    }
    if (!deps_.slices || !deps_.scenes)
    {
        reply(5, "slice_catalog_unavailable", "catalog_unavailable");
        return;
    }

    SliceRoute route;
    if (!deps_.slices->Lookup(slice_id, route))
    {
        // 片首次出现：按片 ID 固定取模选一台在线 scene 并登记归属。
        // 取模是确定性的，多个 game 分片并发遇到同一片也会算出同一实例，不会写冲突。
        std::vector<gb::SceneCandidate> candidates;
        for (const auto& inst : deps_.scenes->Instances("scene"))
        {
            if (!inst.kcp_addr.empty())
                candidates.push_back({inst.instance, inst.kcp_addr});
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const gb::SceneCandidate& a, const gb::SceneCandidate& b) {
                      return a.instance < b.instance;
                  });
        const gb::SceneCandidate* target = gb::SliceDirectory::At(
            candidates, gb::SliceDirectory::PickIndex(slice_id, candidates));
        if (!target)
        {
            reply(6, "no_scene_available", "no_scene_available");
            return;
        }
        if (!deps_.slices->Register(slice_id, *target, player->epoch))
        {
            reply(7, "slice_register_failed", "register_failed");
            return;
        }
        route.slice_id       = slice_id;
        route.scene_instance = target->instance;
        route.kcp_addr       = target->kcp_addr;
        route.epoch          = player->epoch;
        metrics_.OnEnterScene("first_assign");
    }

    resp.set_kcp_addr(route.kcp_addr);
    resp.set_scene_instance(route.scene_instance);
    resp.set_epoch(route.epoch);
    // 直连凭据：目前 scene 侧按 meta.user_unique_id 与消息体 player_id 一致性校验，
    // token 预留给后续鉴权扩展，先带玩家与 epoch 的不可猜测组合。
    resp.set_token(std::to_string(pid) + ":" + std::to_string(player->epoch));
    reply(0, "ok", "ok");
    LOG_INFO("GameTcpHandlers: enter_scene player={} slice={} -> scene[{}] kcp={} epoch={}",
             pid, slice_id, route.scene_instance, route.kcp_addr, route.epoch);
}

} // namespace gb::game
