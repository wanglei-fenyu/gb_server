module;
#include <source_location>
#include "game/game_client.pb.h"
#include "player/player_data.pb.h"
#include "player/player_offline.pb.h"
#include "scene/scene.pb.h"
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <cstdint>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <memory>
module gb.server.game.app;
import gb.base.log;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.worker;
import gb.server.game.core;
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
    net->Listen(
        gb::MT_Game_PlayerDataGet,
        [this](const gb::Meta& meta, gb::SessionPtr session, PlayerDataGetReq msg) {
            OnPlayerDataGet(meta, session, msg);
        },
        "PlayerDataGetReq");
    net->Listen(
        gb::MT_Game_PlayerDataSet,
        [this](const gb::Meta& meta, gb::SessionPtr session, PlayerDataSetReq msg) {
            OnPlayerDataSet(meta, session, msg);
        },
        "PlayerDataSetReq");
    gb::log::Info(std::source_location::current(), "GameTcpHandlers: listening types={} (client_msg) / {} (player_offline) / {} (enter_scene) "
             "/ {} (player_data_get) / {} (player_data_set)",
             static_cast<uint32_t>(gb::MT_Game_ClientMsg),
             static_cast<uint32_t>(gb::MT_Game_PlayerOffline),
             static_cast<uint32_t>(gb::MT_Game_EnterScene),
             static_cast<uint32_t>(gb::MT_Game_PlayerDataGet),
             static_cast<uint32_t>(gb::MT_Game_PlayerDataSet));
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
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player id mismatch meta={} body={}",
                 meta.user_unique_id, msg.player_id());
        metrics_.OnClientMessageDropped("player_id_mismatch");
        return;
    }
    if (!deps_.players)
        return;
    const GamePlayer* player = deps_.players->Find(msg.player_id());
    if (!player)
    {
        // 玩家没在本 game 加载过（或落点已迁移），拒绝转发，避免幽灵消息。
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: unbound player={} seq={}",
                 msg.player_id(), msg.sequence());
        metrics_.OnClientMessageDropped("unbound_player");
        return;
    }
    // 身份校验：客户端消息必须携带登录签发的会话 token（gateway 已首包校验，
    // game 侧独立二次校验，防止绕过 gateway 直连 game 或网关被伪造）。
    if (!gb::security::ConstantTimeEquals(player->token, msg.token()))
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: token mismatch player={} seq={}",
                 msg.player_id(), msg.sequence());
        metrics_.OnClientMessageDropped("token_mismatch");
        return;
    }

    EchoMessage echo = BuildEcho(msg);
    gb::Meta    reply_meta;
    reply_meta.mode           = gb::MsgMode::Msg;
    reply_meta.user_unique_id = msg.player_id();
    reply_meta.type           = gb::MT_Game_ClientEcho;
    // 网关对回包按 Meta 的 (user_unique_id, sequence) 查等待表，不再解析回包 body。
    // 这里必须把请求序号写进 Meta；Body 里的 sequence 仍保持原值供客户端对账。
    reply_meta.sequence       = msg.sequence();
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
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: offline player id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        metrics_.OnPlayerOffline("id_mismatch");
        return;
    }
    if ((deps_.group > 0 && msg.group() != 0 && msg.group() != deps_.group) ||
        (deps_.instance > 0 && msg.game_instance() != 0 &&
         msg.game_instance() != deps_.instance))
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: offline target mismatch player={} group={} game={} "
                 "(local group={} game={})",
                 pid, msg.group(), msg.game_instance(), deps_.group, deps_.instance);
        metrics_.OnPlayerOffline("target_mismatch");
        return;
    }
    if (!deps_.players)
        return;

    const OfflineOutcome outcome = RemovePlayerOnOffline(*deps_.players, pid, msg.epoch());
    if (outcome == OfflineOutcome::Removed || outcome == OfflineOutcome::StaleEpoch)
        EvictPlayerData(pid); // 下线/旧代次通知：释放内存态，下次登录重新从存档加载
    switch (outcome)
    {
        case OfflineOutcome::Removed:
            metrics_.OnPlayerOffline("removed");
            gb::log::Info(std::source_location::current(), "GameTcpHandlers: player offline player={} group={} game={} gate={} "
                     "epoch={} reason={} removed",
                     pid, msg.group(), msg.game_instance(), msg.gate_instance(),
                     msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::StaleEpoch:
            metrics_.OnPlayerOffline("stale_epoch");
            gb::log::Warn(std::source_location::current(), "GameTcpHandlers: stale offline ignored player={} notify_epoch={} "
                     "reason={}",
                     pid, msg.epoch(), msg.reason());
            break;
        case OfflineOutcome::NotFound:
            metrics_.OnPlayerOffline("not_found");
            gb::log::Debug(std::source_location::current(), "GameTcpHandlers: offline ignored player={} (not in this game)",
                      pid);
            break;
    }
}

void GameTcpHandlers::OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session,
                                   const EnterSceneReq& msg)
{
    const uint64_t pid      = msg.player_id();
    const uint64_t slice_id = msg.slice_id();
    const uint64_t sequence = msg.sequence();

    // 玩家与登录 token 在校验分支前查出来：回包下发的直连凭据就是该会话 token。
    const GamePlayer* entry_player = deps_.players ? deps_.players->Find(pid) : nullptr;
    std::string entry_token = entry_player ? entry_player->token : std::string();
    auto send = [this, session, pid, slice_id, sequence, entry_token](
                    int code, std::string message, const std::string& kcp_addr,
                    int scene_instance, uint64_t epoch, const char* metric_result) {
        EnterSceneResp resp;
        resp.set_code(code);
        resp.set_message(std::move(message));
        resp.set_player_id(pid);
        resp.set_slice_id(slice_id);
        resp.set_sequence(sequence);
        resp.set_conv(0); // 0 表示 conv 由客户端自取，KcpListener 按首包 conv 建会话
        if (code == 0)
        {
            resp.set_kcp_addr(kcp_addr);
            resp.set_scene_instance(scene_instance);
            resp.set_epoch(epoch);
            // 直连凭据：登录签发的同一会话 token；scene 首包会拿它向 db 校验归属与有效性。
            resp.set_token(entry_token);
        }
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
        send(1, "blacklisted", {}, 0, 0, "blacklisted");
        return;
    }
    if (pid == 0 || meta.user_unique_id != pid)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: enter_scene player id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        send(2, "player_id_mismatch", {}, 0, 0, "player_id_mismatch");
        return;
    }
    const GamePlayer* player = entry_player;
    if (!player)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: enter_scene unbound player={}", pid);
        send(3, "unbound_player", {}, 0, 0, "unbound_player");
        return;
    }
    if (!gb::security::ConstantTimeEquals(player->token, msg.token()))
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: enter_scene token mismatch player={}", pid);
        send(8, "token_mismatch", {}, 0, 0, "token_mismatch");
        return;
    }
    if (!gb::SliceId::IsValid(slice_id))
    {
        send(4, "slice_id_required", {}, 0, 0, "slice_id_required");
        return;
    }
    if (!deps_.resolver || !deps_.scenes)
    {
        send(5, "resolver_unavailable", {}, 0, 0, "catalog_unavailable");
        return;
    }

    // 首次分配候选：按片 ID 固定取模选一台当前在线的 scene（etcd 快照）。
    // 是否已登记、最终归属是谁，一律以 db 查 Redis <cluster>:slices 的返回为准（无本地缓存）。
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
        send(6, "no_scene_available", {}, 0, 0, "no_scene_available");
        return;
    }

    const uint64_t epoch     = player->epoch;
    const SceneCandidate candidate = *target;
    deps_.resolver->Resolve(
        slice_id, candidate, epoch,
        [this, send = std::move(send), pid, slice_id, epoch](
            int code, const SliceRoute& route, const std::string& message) mutable {
            if (code != 0)
            {
                gb::log::Warn(std::source_location::current(), "GameTcpHandlers: enter_scene resolve failed player={} slice={} "
                         "code={} msg={}",
                         pid, slice_id, code, message);
                send(7, message.empty() ? "resolve_failed" : message, {}, 0, 0,
                     "resolve_failed");
                return;
            }
            send(0, "ok", route.kcp_addr, route.scene_instance, epoch, "ok");
            gb::log::Info(std::source_location::current(), "GameTcpHandlers: enter_scene player={} slice={} -> scene[{}] kcp={} epoch={}",
                     pid, slice_id, route.scene_instance, route.kcp_addr, epoch);
        });
}

void GameTcpHandlers::EvictPlayerData(uint64_t player_id)
{
    data_entries_.erase(player_id);
}

void GameTcpHandlers::WithPlayerDataEntry(uint64_t player_id, uint64_t epoch, PlayerDataReady ready)
{
    auto it = data_entries_.find(player_id);
    if (it != data_entries_.end())
    {
        if (it->second.epoch == epoch)
        {
            ready(&it->second, 0, "");
            return;
        }
        // 会话代次变化（顶号，或玩家换了 game 又回来）：旧内存态可能已落后于存档，必须重读。
        data_entries_.erase(it);
    }
    if (!deps_.player_data)
    {
        ready(nullptr, 4, "player_data store unavailable");
        return;
    }
    auto worker = gb::WorkerManager::Instance()->GetCurWorker();
    if (!worker)
        return;

    deps_.player_data->Load(player_id,
        [this, worker, player_id, epoch, ready = std::move(ready)](const PlayerDataResult& r) mutable {
            worker->Post([this, player_id, epoch, ready = std::move(ready), r]() mutable {
                if (r.code != 0)
                {
                    ready(nullptr, 6, r.message.empty() ? "mongodb error" : r.message);
                    return;
                }
                PlayerDataEntry entry;
                entry.epoch  = epoch;
                entry.exists = r.exists;
                if (r.exists)
                    entry.state.LoadPersisted(PlayerData{r.level, r.exp});
                else
                    entry.state.CreateDefault();
                auto [inserted, inserted_ok] = data_entries_.emplace(player_id, std::move(entry));
                (void)inserted_ok;
                ready(&inserted->second, 0, "");
            });
        });
}

void GameTcpHandlers::OnPlayerDataGet(const gb::Meta& meta, const gb::SessionPtr& session,
                                      const PlayerDataGetReq& msg)
{
    const uint64_t pid = msg.player_id();
    const uint64_t seq = msg.sequence();
    auto send = [session, pid, seq](int code, std::string message, bool exists,
                                    int level, int64_t exp) {
        PlayerDataGetResp resp;
        resp.set_code(code);
        resp.set_message(std::move(message));
        resp.set_player_id(pid);
        resp.set_sequence(seq);
        resp.set_exists(exists);
        resp.set_level(level);
        resp.set_exp(exp);
        gb::Meta out;
        out.mode           = gb::MsgMode::Msg;
        out.user_unique_id = pid;
        out.type           = static_cast<uint32_t>(gb::MT_Game_PlayerDataGetResp);
        out.sequence       = seq;
        gb::NetworkManager::Instance()->Send(session, out, resp);
    };

    if (pid == 0 || meta.user_unique_id != pid)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_get id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        metrics_.OnPlayerDataGet("id_mismatch");
        send(2, "player_id_mismatch", false, 0, 0);
        return;
    }
    if (!deps_.players)
        return;
    const GamePlayer* get_player = deps_.players->Find(pid);
    if (!get_player)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_get unbound player={}", pid);
        metrics_.OnPlayerDataGet("unbound_player");
        send(3, "unbound_player", false, 0, 0);
        return;
    }
    if (!gb::security::ConstantTimeEquals(get_player->token, msg.token()))
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_get token mismatch player={}", pid);
        metrics_.OnPlayerDataGet("token_mismatch");
        send(7, "token_mismatch", false, 0, 0);
        return;
    }
    const uint64_t epoch = get_player->epoch;

    // 读：首次访问从 Mongo 载入内存态，之后直接读内存（不再每次打 Mongo）。
    WithPlayerDataEntry(pid, epoch,
        [this, send = std::move(send)](PlayerDataEntry* entry, int code, const std::string& message) mutable {
            if (!entry)
            {
                metrics_.OnPlayerDataGet(code == 4 ? "store_unavailable" : "error");
                send(code, message, false, 0, 0);
                return;
            }
            const auto& cur = entry->state.Current();
            metrics_.OnPlayerDataGet(entry->exists ? "ok" : "not_found");
            send(0, "", entry->exists,
                 entry->exists ? cur.level : 0,
                 entry->exists ? cur.exp : 0);
        });
}

void GameTcpHandlers::OnPlayerDataSet(const gb::Meta& meta, const gb::SessionPtr& session,
                                      const PlayerDataSetReq& msg)
{
    const uint64_t pid = msg.player_id();
    const uint64_t seq = msg.sequence();
    auto send = [session, pid, seq](int code, std::string message, int level,
                                    int64_t exp, bool created) {
        PlayerDataSetResp resp;
        resp.set_code(code);
        resp.set_message(std::move(message));
        resp.set_player_id(pid);
        resp.set_sequence(seq);
        resp.set_level(level);
        resp.set_exp(exp);
        resp.set_created(created);
        gb::Meta out;
        out.mode           = gb::MsgMode::Msg;
        out.user_unique_id = pid;
        out.type           = static_cast<uint32_t>(gb::MT_Game_PlayerDataSetResp);
        out.sequence       = seq;
        gb::NetworkManager::Instance()->Send(session, out, resp);
    };

    if (pid == 0 || meta.user_unique_id != pid)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_set id mismatch meta={} body={}",
                 meta.user_unique_id, pid);
        metrics_.OnPlayerDataSet("id_mismatch");
        send(2, "player_id_mismatch", 0, 0, false);
        return;
    }
    if (!deps_.players)
        return;
    const GamePlayer* set_player = deps_.players->Find(pid);
    if (!set_player)
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_set unbound player={}", pid);
        metrics_.OnPlayerDataSet("unbound_player");
        send(3, "unbound_player", 0, 0, false);
        return;
    }
    if (!gb::security::ConstantTimeEquals(set_player->token, msg.token()))
    {
        gb::log::Warn(std::source_location::current(), "GameTcpHandlers: player_data_set token mismatch player={}", pid);
        metrics_.OnPlayerDataSet("token_mismatch");
        send(7, "token_mismatch", 0, 0, false);
        return;
    }
    std::string verr;
    if (!ValidatePlayerData(msg.level(), msg.exp(), verr))
    {
        metrics_.OnPlayerDataSet("invalid");
        send(5, verr, 0, 0, false);
        return;
    }
    const uint64_t epoch = set_player->epoch;
    const int      level = msg.level();
    const int64_t  exp   = msg.exp();
    auto worker = gb::WorkerManager::Instance()->GetCurWorker();
    if (!worker)
        return;

    WithPlayerDataEntry(pid, epoch,
        [this, worker, send = std::move(send), pid, level, exp](PlayerDataEntry* entry, int code,
                                                                const std::string& message) mutable {
            if (!entry)
            {
                metrics_.OnPlayerDataSet(code == 4 ? "store_unavailable" : "error");
                send(code, message, 0, 0, false);
                return;
            }
            PlayerData next = entry->state.Current();
            next.level = level;
            next.exp   = exp;
            // 基线是“上次成功落库的值”；与 next 做 diff：
            //   无变化 → SavePatch 不访问 Mongo；有变化 → 只 $set 变化字段。
            const PlayerData baseline = entry->state.Baseline();
            const bool       force    = !entry->exists; // 存档不存在时首次写入即使等于默认值也落库
            const uint64_t   pid_copy = pid;
            deps_.player_data->SavePatch(
                pid, next, baseline, force,
                [this, worker, send = std::move(send), pid_copy, level, exp, next](
                    const PlayerDataResult& r) mutable {
                    worker->Post([this, send = std::move(send), r, pid_copy, level, exp, next]() mutable {
                        if (r.code != 0)
                        {
                            metrics_.OnPlayerDataSet("error");
                            send(6, r.message.empty() ? "mongodb error" : r.message, 0, 0, false);
                            return;
                        }
                        // 成功后才推进内存态与基线；期间若离线被清缓存则只回包不改内存。
                        auto cit = data_entries_.find(pid_copy);
                        if (cit != data_entries_.end())
                        {
                            cit->second.state.Mutable() = next;
                            cit->second.state.Commit();
                            cit->second.exists = true;
                        }
                        if (r.changed)
                        {
                            metrics_.OnPlayerDataSet(r.created ? "created" : "updated");
                            gb::log::Info(std::source_location::current(),
                                          "GameTcpHandlers: player_data saved player={} level={} exp={} created={}",
                                          pid_copy, level, exp, r.created);
                        }
                        else
                        {
                            // 与基线一致：未访问 Mongo（“没变化就不存”）。
                            metrics_.OnPlayerDataSet("unchanged");
                        }
                        send(0, "", r.level, r.exp, r.created);
                    });
                });
        });
}

} // namespace gb::game
