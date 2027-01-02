module;
#include <source_location>
#include "common/common.pb.h"
#include "session/session.pb.h"
#include "player/player_offline.pb.h"
#include "scene/scene.pb.h"
#include <chrono>
#include <string>
#include <utility>

#include <vector>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.server.scene.app;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.nats;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.network;
import gb.runtime.router;
import gb.runtime.worker;
import gb.server.scene.core;
namespace gb::scene
{

namespace
{

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void IncDropped(const gb::metrics::SceneMetrics& metrics, const char* reason)
{
    metrics.OnDropped(reason);
}

void SendSceneReply(const gb::SessionPtr& session,
                    int32_t code,
                    std::string message,
                    uint64_t player_id,
                    uint64_t scene_id,
                    uint32_t op,
                    const std::string& payload,
                    uint64_t sequence)
{
    if (!session)
        return;
    SceneReply reply;
    reply.set_code(code);
    reply.set_message(std::move(message));
    reply.set_player_id(player_id);
    reply.set_scene_id(scene_id);
    reply.set_op(op);
    reply.set_payload(payload);
    reply.set_sequence(sequence);

    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.user_unique_id = player_id;
    meta.type           = static_cast<uint32_t>(gb::MT_Scene_Reply);
    meta.sequence       = sequence;
    gb::NetworkManager::Instance()->Send(session, meta, reply);
}

/// 关闭直连会话统一投递回它自己的 io_context：会话/传输层不是线程安全的，
/// 从 Worker 线程直接 close 会与 update timer / 收发链竞争。
void CloseSessionAsync(const gb::SessionPtr& session)
{
    if (!session || session->is_closed())
        return;
    Asio::post(session->ioservice(), [session]() { session->ShutDown(); });
}

/// 把回包投回指定 Worker 线程执行（业务回包保持在线程归属内）。
/// close_after_send 非空时，在该线程发完回包后再异步关闭该会话（离开场景片时用）：
/// Send 先把数据排进 KCP 队列，随后投递的 ShutDown 会 flush 已排队段再释放会话。
void PostReplyToWorker(size_t worker_index,
                       const gb::SessionPtr& session,
                       int32_t code,
                       std::string message,
                       uint64_t player_id,
                       uint64_t scene_id,
                       uint32_t op,
                       std::string payload,
                       uint64_t sequence,
                       const gb::SessionPtr& close_after_send = nullptr)
{
    auto worker = gb::WorkerManager::Instance()->GetWorker(worker_index);
    if (!worker)
        return;
    const bool posted = worker->Post(
        [session, code, message = std::move(message), player_id, scene_id, op,
         payload = std::move(payload), sequence, close_after_send]() {
            SendSceneReply(session, code, message, player_id, scene_id, op, payload, sequence);
            if (close_after_send)
                CloseSessionAsync(close_after_send);
        });
    if (!posted)
        gb::log::Warn(std::source_location::current(), "SceneHandlers: reply post failed worker={}", worker_index);
}

/// 通知 db 覆盖写 / 条件删除玩家场景位置（Redis <cluster>:player_scene:<player_id>）。
/// 发布不等回包：位置写入失败有长 TTL 与下次进入覆盖兜底，不阻塞场景回包路径。
void PublishScenePresence(uint32_t msg_type, uint64_t player_id, uint64_t slice_id,
                          int scene_instance, const std::string& kcp_addr)
{
    auto* nats = gb::NatsManager::Instance();
    if (!nats || !nats->IsConnected() || player_id == 0 || slice_id == 0 ||
        scene_instance <= 0)
        return;
    ScenePresenceRequest req;
    req.set_player_id(player_id);
    req.set_slice_id(slice_id);
    req.set_scene_instance(scene_instance);
    if (msg_type == static_cast<uint32_t>(gb::MT_Scene_Presence_Bind))
        req.set_kcp_addr(kcp_addr);
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.user_unique_id = player_id;
    meta.type           = msg_type;
    nats->Publish(gb::nats::Any("db", "req"), meta, req);
}

/// 新 Owner 接管后清理旧分片可能残留的过期副本：只按进入代次清本地成员，
/// 不发布场景位置删除、不解绑实体路由、不关闭会话（新 Owner 正在使用该玩家）。
/// new_session 非空且与被清理副本的旧会话不是同一条时，关闭旧会话（如重新登录换了新连接），
/// 避免旧 KCP 会话无人回收；同一条会话（同登录内切图）不会关闭。
void EvictPreviousOwnerCopy(const gb::ShardSet<SceneShard>* shards,
                            const SceneEnterTable::Ticket& ticket,
                            uint32_t new_owner,
                            const gb::SessionPtr& new_session)
{
    if (!shards || ticket.previous_worker == 0 || ticket.previous_worker == new_owner)
        return;
    auto prev_shard  = shards->AtWorkerIndex(ticket.previous_worker);
    auto prev_worker = gb::WorkerManager::Instance()->GetWorker(ticket.previous_worker);
    if (!prev_shard || !prev_worker)
        return;
    const bool posted = prev_worker->Post(
        [prev_shard, player_id = ticket.player_id, generation = ticket.generation, new_session]() {
            uint64_t left_scene = 0;
            gb::SessionPtr removed_session;
            if (!prev_shard->EvictStaleCopy(player_id, generation, &left_scene, &removed_session))
                return;
            if (left_scene != 0)
                prev_shard->DestroySceneIfEmpty(left_scene);
            if (new_session && removed_session && removed_session != new_session)
                CloseSessionAsync(removed_session);
            gb::log::Info(std::source_location::current(),
                          "SceneHandlers: stale scene copy evicted player={} left_slice={} shard={} generation={}",
                          player_id, left_scene, prev_shard->ShardIndex(), generation);
        });
    if (!posted)
        gb::log::Warn(std::source_location::current(),
                      "SceneHandlers: stale copy evict post failed worker={} player={}",
                      ticket.previous_worker, ticket.player_id);
}

/// 在场景片 Owner Worker 上执行：加入片（搬家）→ 注册玩家实体路由 → 生效后回 ack。
/// 片的 Owner Worker 一律查 SliceWorkerTable 全局映射表，不再按 scene_id 隐式取模。
/// 只有 ticket 仍是该玩家最新进入代次时才会写入分片并提交绑定（见 SceneEnterTable）。
void PerformEnter(const gb::metrics::SceneMetrics& metrics,
                  const std::shared_ptr<SceneShard>& shard,
                  const gb::ShardSet<SceneShard>* shards,
                  uint64_t player_id,
                  uint64_t scene_id,
                  const gb::SessionPtr& session,
                  uint64_t sequence,
                  int scene_instance,
                  const std::string& kcp_addr,
                  const SceneEnterTable::Ticket& ticket)
{
    if (!shard)
        return;
    const uint32_t owner_worker = gb::SliceWorkerTable::Instance().Resolve(scene_id);
    if (owner_worker == 0 || !shard->OwnsWorker(owner_worker) || owner_worker != ticket.owner_worker)
    {
        gb::log::Error(std::source_location::current(), "SceneHandlers: shard {} does not own slice {} (player={} owner_worker={})",
                  shard->ShardIndex(), scene_id, player_id, owner_worker);
        IncDropped(metrics, "wrong_owner");
        return;
    }
    // 防御：本片已托管更高登录代次的玩家时，旧登录的迟到 enter 不覆盖它。
    if (shard->HasPlayer(player_id))
    {
        const uint64_t current_epoch = shard->EpochOf(player_id);
        if (current_epoch != 0 && ticket.epoch != 0 && ticket.epoch < current_epoch)
        {
            IncDropped(metrics, "stale_enter_epoch");
            gb::log::Warn(std::source_location::current(),
                          "SceneHandlers: stale enter epoch dropped player={} slice={} epoch={} current_epoch={} shard={}",
                          player_id, scene_id, ticket.epoch, current_epoch, shard->ShardIndex());
            return;
        }
    }

    uint64_t old_scene = 0;
    gb::SessionPtr previous_session;
    const bool applied = SceneEnterTable::Instance().RunIfCurrent(ticket, [&]() {
        if (shard->HasPlayer(player_id))
            previous_session = shard->SessionOf(player_id);
        old_scene = shard->Enter(player_id, scene_id, session, NowMs(), ticket.epoch, ticket.generation);
        if (old_scene != 0 && old_scene != scene_id)
            shard->DestroySceneIfEmpty(old_scene);

        // 搬完家注册到对应的实体路由表（player_id -> worker）；绑定在快照发布后生效，
        // 之后再回 ack，避免后续消息在绑定生效前被 Router 按「未绑定」丢弃。
        // 回调时再查实体路由：同一批绑定若已被更新的 enter 覆盖到别的 Worker，本次 ack/位置写入已过期。
        gb::NetworkManager::Instance()->GetRouter().SubmitBindSingle(
            player_id, owner_worker,
            [owner_worker, player_id, scene_id, session, sequence, scene_instance,
             kcp_addr = kcp_addr]() {
                auto& router = gb::NetworkManager::Instance()->GetRouter();
                if (router.LookupEntityWorker(player_id) != owner_worker)
                {
                    gb::log::Warn(std::source_location::current(),
                                  "SceneHandlers: stale enter bind callback skipped player={} slice={} worker={}",
                                  player_id, scene_id, owner_worker);
                    return;
                }
                // 进入成功：覆盖写玩家场景位置（<cluster>:player_scene:<player_id>）
                PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Bind),
                                     player_id, scene_id, scene_instance, kcp_addr);
                PostReplyToWorker(owner_worker, session, 0, "entered", player_id, scene_id,
                                  kSceneOpEnter, "", sequence);
            });
    });
    if (!applied)
    {
        IncDropped(metrics, "stale_enter");
        gb::log::Info(std::source_location::current(),
                      "SceneHandlers: stale enter dropped player={} slice={} generation={} shard={}",
                      player_id, scene_id, ticket.generation, shard->ShardIndex());
        // 本票据虽已不是最新代次，仍要清掉它登记时记录的旧 Owner 上的过期副本；
        // 阈值用本票据代次，更新的副本（更高代次）不会被误删。这里不传新会话：
        // 最新代次可能仍复用同一条连接，无法判断旧会话是否已被最新票据接管，留给新 Owner 的清理处理。
        EvictPreviousOwnerCopy(shards, ticket, owner_worker, gb::SessionPtr{});
        return;
    }
    // 同片旧副本若持有别的直连会话（例如重新登录换了新连接），关闭旧会话；同一条会话不关。
    if (previous_session && previous_session != session)
        CloseSessionAsync(previous_session);
    EvictPreviousOwnerCopy(shards, ticket, owner_worker, session);
    metrics.OnEnter();
    gb::log::Info(std::source_location::current(), "SceneHandlers: player={} enter slice={} owner_worker={} prev_slice={} shard={} "
             "epoch={} generation={} entity_route=registered",
             player_id, scene_id, owner_worker, old_scene, shard->ShardIndex(), ticket.epoch, ticket.generation);
}

/// 在场景 Owner Worker 上执行：移出场景 → 提交解绑 → 生效后回 ack。
void PerformLeave(const gb::metrics::SceneMetrics& metrics,
                  const std::shared_ptr<SceneShard>& shard,
                  size_t shard_count,
                  uint64_t player_id,
                  uint64_t scene_id,
                  const gb::SessionPtr& session,
                  uint64_t sequence,
                  int scene_instance,
                  const std::string& kcp_addr,
                  uint64_t epoch)
{
    if (!shard)
        return;
    if (!shard->HasPlayer(player_id))
    {
        SendSceneReply(session, 1, "not_in_scene", player_id, scene_id, kSceneOpLeave,
                       "", sequence);
        return;
    }
    const uint64_t current_scene = shard->SceneOf(player_id);
    if (scene_id != 0 && current_scene != scene_id)
    {
        SendSceneReply(session, 2, "scene_mismatch", player_id, scene_id, kSceneOpLeave,
                       "", sequence);
        IncDropped(metrics, "leave_scene_mismatch");
        return;
    }
    // 旧登录会话的 leave 不能移出新 epoch 的玩家；switch-enter 尚未认证时这里补上 epoch。
    if (!shard->MatchesOrAdoptEpoch(player_id, epoch))
    {
        IncDropped(metrics, "leave_stale_epoch");
        SendSceneReply(session, 2, "session_mismatch", player_id, scene_id, kSceneOpLeave,
                       "", sequence);
        return;
    }

    const uint64_t generation = shard->EnterGenerationOf(player_id);
    uint64_t left_scene = 0;
    gb::SessionPtr leaving_session;
    shard->Leave(player_id, &left_scene, &leaving_session);
    if (left_scene != 0)
        shard->DestroySceneIfEmpty(left_scene);
    SceneEnterTable::Instance().EndIfCurrent(player_id, generation);

    const uint32_t owner_worker = static_cast<uint32_t>(shard->ShardIndex() + 1);
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbindIf(
        player_id, owner_worker,
        [owner_worker, player_id, left_scene, session, leaving_session, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            // 条件删除玩家场景位置：仅当记录的 scene_instance + slice_id 与本次一致才删
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            // 退出场景片同时销毁该玩家的直连会话（回包发出后再关，见 PostReplyToWorker）。
            PostReplyToWorker(owner_worker, session, 0, "left", player_id, left_scene,
                              kSceneOpLeave, "", sequence, leaving_session);
        },
        [owner_worker, player_id, left_scene, session, sequence]() {
            // 实体路由已归别的 Worker：不删新 Owner 的场景位置、不关可能被新 Owner 使用的会话，只回 leave ack。
            gb::log::Info(std::source_location::current(),
                          "SceneHandlers: leave unbind skipped (route moved) player={} slice={} worker={}",
                          player_id, left_scene, owner_worker);
            PostReplyToWorker(owner_worker, session, 0, "left", player_id, left_scene,
                              kSceneOpLeave, "", sequence);
        });
    metrics.OnLeave();
    gb::log::Info(std::source_location::current(), "SceneHandlers: player={} leave scene={} shard={}", player_id, left_scene,
             shard->ShardIndex());
    (void)shard_count;
}

/// 在场景 Owner Worker 上执行：场景内动作广播给同场景全部玩家（含自己）。
void PerformAction(const gb::metrics::SceneMetrics& metrics,
                   const std::shared_ptr<SceneShard>& shard,
                   uint64_t player_id,
                   uint64_t scene_id,
                   const std::string& payload,
                   const gb::SessionPtr& session,
                   uint64_t sequence,
                   uint64_t epoch)
{
    if (!shard)
        return;
    if (!shard->InScene(player_id, scene_id))
    {
        IncDropped(metrics, "scene_mismatch");
        SendSceneReply(session, 2, "not_in_scene", player_id, scene_id, kSceneOpAction,
                       "", sequence);
        return;
    }
    // 旧登录会话不能操作新 epoch 的玩家；switch-enter 尚未认证时这里补上权威 epoch。
    if (!shard->MatchesOrAdoptEpoch(player_id, epoch))
    {
        IncDropped(metrics, "action_stale_epoch");
        SendSceneReply(session, 2, "session_mismatch", player_id, scene_id, kSceneOpAction,
                       "", sequence);
        return;
    }
    // 会话绑定校验：已被其他连接占用时拒绝，陌生/旧连接不能给当前玩家续命或覆盖下行会话。
    if (!shard->TouchPlayer(player_id, session, NowMs()))
    {
        IncDropped(metrics, "session_mismatch");
        SendSceneReply(session, 2, "session_mismatch", player_id, scene_id, kSceneOpAction,
                       "", sequence);
        return;
    }

    size_t targets = 0;
    shard->ForEachPlayerInScene(
        scene_id, [&](uint64_t target_player, const gb::SessionPtr& target_session) {
            if (!target_session)
                return;
            SendSceneReply(target_session, 0, "action", player_id, scene_id, kSceneOpAction,
                           payload, sequence);
            ++targets;
        });
    (void)targets;
    metrics.OnAction();
    gb::log::Debug(std::source_location::current(), "SceneHandlers: action scene={} from={} targets={}", scene_id, player_id,
              targets);
}

/// 在持有该玩家的分片 Worker 上执行：移出场景 + 回收空场景 + 提交解绑。
void EvictOfflineLocal(const gb::metrics::SceneMetrics& metrics,
                       const std::shared_ptr<SceneShard>& shard, uint64_t player_id,
                       const std::string& reason, int scene_instance,
                       const std::string& kcp_addr)
{
    if (!shard)
        return;
    const uint64_t generation = shard->EnterGenerationOf(player_id);
    uint64_t left_scene = 0;
    gb::SessionPtr offline_session;
    if (!shard->EvictPlayer(player_id, &left_scene, &offline_session))
    {
        metrics.OnOfflineIgnored();
        gb::log::Debug(std::source_location::current(), "SceneHandlers: offline ignored player={} (not in scene) shard={}",
                  player_id, shard->ShardIndex());
        return;
    }
    SceneEnterTable::Instance().EndIfCurrent(player_id, generation);
    // 玩家离线：删除实体路由表项（player_id -> worker）。片归属是长期业务状态，
    // 保留在 SliceWorkerTable 里，避免后续玩家进同一片时片在 Worker 间漂移。
    const uint32_t owner_worker = static_cast<uint32_t>(shard->ShardIndex() + 1);
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbindIf(
        player_id, owner_worker,
        [player_id, left_scene, scene_instance, kcp_addr, offline_session]() {
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            // 离线/断线同步销毁该玩家的场景直连会话，否则 KCP 无连接关闭语义会永久占着连接数。
            CloseSessionAsync(offline_session);
        },
        [player_id, left_scene, owner_worker]() {
            // 实体路由已归别的 Worker：只清掉了本片的过期副本，不能删新 Owner 的位置/关它的会话。
            gb::log::Info(std::source_location::current(),
                          "SceneHandlers: offline unbind skipped (route moved) player={} slice={} worker={}",
                          player_id, left_scene, owner_worker);
        });
    metrics.OnOfflineRemoved();
    gb::log::Info(std::source_location::current(), "SceneHandlers: player={} offline removed slice={} shard={} reason={} "
             "entity_route=removed",
             player_id, left_scene, shard->ShardIndex(), reason);
}

// ── 跨实例切图（NATS 定向 scene.switch.<本实例号>）──────────────────────
// 帧格式与客户端直连完全一致（Meta + SceneClientMessage），回包统一 SceneReply：
//   op=enter → 把玩家迁入指定片；op=leave → 把玩家从当前片移出并解绑实体路由。
// 发布方按目标 scene 实例号定向发，因此只有被点名的实例会处理，
// 不经过队列组负载、也不会被其它实例重复消费。
uint64_t SceneSwitchKey(const gb::Meta& /*meta*/, const std::vector<uint8_t>& data)
{
    SceneClientMessage msg;
    if (msg.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
        msg.player_id() != 0)
        return msg.player_id();
    return 0;
}

gb::Meta SwitchReplyMeta(const gb::Meta& req, uint64_t player_id)
{
    gb::Meta out;
    out.mode           = gb::MsgMode::Response;
    out.user_unique_id = player_id;
    out.type           = static_cast<uint32_t>(gb::MT_Scene_Reply);
    out.method         = req.method;
    out.sequence       = req.sequence;
    return out;
}

void ReplyScene(const std::string& reply_to, const gb::Meta& req, int32_t code,
                std::string message, uint64_t player_id, uint64_t scene_id,
                uint32_t op, uint64_t sequence)
{
    if (reply_to.empty())
        return;
    SceneReply reply;
    reply.set_code(code);
    reply.set_message(std::move(message));
    reply.set_player_id(player_id);
    reply.set_scene_id(scene_id);
    reply.set_op(op);
    reply.set_sequence(sequence);
    gb::NatsManager::Instance()->Reply(reply_to, SwitchReplyMeta(req, player_id), reply);
}

/// 在目标片 Owner Worker 上执行：移出本地旧片 → 加入目标片 → 绑定实体路由 → 生效后回 ack。
void PerformSwitchEnter(const gb::metrics::SceneMetrics& metrics,
                        const std::shared_ptr<SceneShard>& shard,
                        const gb::ShardSet<SceneShard>* shards,
                        uint64_t player_id, uint64_t scene_id,
                        const gb::Meta& req, const std::string& reply_to,
                        uint64_t sequence, int scene_instance,
                        const std::string& kcp_addr,
                        const SceneEnterTable::Ticket& ticket)
{
    if (!shard)
        return;
    const uint32_t owner_worker = gb::SliceWorkerTable::Instance().Resolve(scene_id);
    if (owner_worker == 0 || !shard->OwnsWorker(owner_worker) || owner_worker != ticket.owner_worker)
    {
        gb::log::Error(std::source_location::current(), "SceneHandlers: switch shard {} does not own slice {} (player={} owner={})",
                  shard->ShardIndex(), scene_id, player_id, owner_worker);
        metrics.OnDropped("switch_wrong_owner");
        ReplyScene(reply_to, req, 3, "wrong_owner", player_id, scene_id, kSceneOpEnter, sequence);
        return;
    }
    if (shard->HasPlayer(player_id))
    {
        const uint64_t current_epoch = shard->EpochOf(player_id);
        if (current_epoch != 0 && ticket.epoch != 0 && ticket.epoch < current_epoch)
        {
            metrics.OnDropped("switch_stale_enter_epoch");
            ReplyScene(reply_to, req, 2, "stale_enter", player_id, scene_id, kSceneOpEnter, sequence);
            return;
        }
    }

    // 定向请求没有客户端会话：玩家随后按 game 下发的 kcp_addr 直连本实例，
    // 直连首包会由 SceneShard::SetSession 把下行连接补上。
    uint64_t old_scene = 0;
    const bool applied = SceneEnterTable::Instance().RunIfCurrent(ticket, [&]() {
        old_scene = shard->Enter(player_id, scene_id, gb::SessionPtr{}, NowMs(),
                                 ticket.epoch, ticket.generation);
        if (old_scene != 0 && old_scene != scene_id)
            shard->DestroySceneIfEmpty(old_scene);

        gb::NetworkManager::Instance()->GetRouter().SubmitBindSingle(
            player_id, owner_worker,
            [req, reply_to, player_id, scene_id, sequence, scene_instance,
             kcp_addr = kcp_addr, owner_worker]() {
                auto& router = gb::NetworkManager::Instance()->GetRouter();
                if (router.LookupEntityWorker(player_id) != owner_worker)
                {
                    gb::log::Warn(std::source_location::current(),
                                  "SceneHandlers: stale switch-enter bind callback skipped player={} slice={} worker={}",
                                  player_id, scene_id, owner_worker);
                    ReplyScene(reply_to, req, 2, "stale_enter", player_id, scene_id,
                               kSceneOpEnter, sequence);
                    return;
                }
                PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Bind),
                                     player_id, scene_id, scene_instance, kcp_addr);
                ReplyScene(reply_to, req, 0, "switched", player_id, scene_id,
                           kSceneOpEnter, sequence);
            });
    });
    if (!applied)
    {
        metrics.OnDropped("switch_stale_enter");
        gb::log::Info(std::source_location::current(),
                      "SceneHandlers: stale switch-enter dropped player={} slice={} generation={} shard={}",
                      player_id, scene_id, ticket.generation, shard->ShardIndex());
        EvictPreviousOwnerCopy(shards, ticket, owner_worker, gb::SessionPtr{});
        ReplyScene(reply_to, req, 2, "stale_enter", player_id, scene_id, kSceneOpEnter, sequence);
        return;
    }
    EvictPreviousOwnerCopy(shards, ticket, owner_worker, gb::SessionPtr{});
    metrics.OnEnter();
    gb::log::Info(std::source_location::current(), "SceneHandlers: switch-enter player={} slice={} owner_worker={} prev_slice={} "
             "shard={} epoch={} generation={} entity_route=registered",
             player_id, scene_id, owner_worker, old_scene, shard->ShardIndex(), ticket.epoch, ticket.generation);
}

/// 在当前片 Owner Worker 上执行：移出场景 → 解绑实体路由 → 生效后回 ack。
void PerformSwitchLeave(const gb::metrics::SceneMetrics& metrics,
                        const std::shared_ptr<SceneShard>& shard,
                        uint64_t player_id, uint64_t scene_id,
                        const gb::Meta& req, const std::string& reply_to,
                        uint64_t sequence, int scene_instance,
                        const std::string& kcp_addr)
{
    if (!shard)
        return;
    if (!shard->HasPlayer(player_id))
    {
        ReplyScene(reply_to, req, 1, "not_in_scene", player_id, scene_id,
                   kSceneOpLeave, sequence);
        return;
    }
    const uint64_t current_scene = shard->SceneOf(player_id);
    if (scene_id != 0 && current_scene != scene_id)
    {
        metrics.OnDropped("switch_leave_scene_mismatch");
        ReplyScene(reply_to, req, 2, "scene_mismatch", player_id, scene_id,
                   kSceneOpLeave, sequence);
        return;
    }

    uint64_t left_scene = 0;
    gb::SessionPtr leaving_session;
    const uint64_t generation = shard->EnterGenerationOf(player_id);
    shard->Leave(player_id, &left_scene, &leaving_session);
    if (left_scene != 0)
        shard->DestroySceneIfEmpty(left_scene);
    SceneEnterTable::Instance().EndIfCurrent(player_id, generation);

    const uint32_t owner_worker = static_cast<uint32_t>(shard->ShardIndex() + 1);
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbindIf(
        player_id, owner_worker,
        [req, reply_to, player_id, left_scene, leaving_session, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            ReplyScene(reply_to, req, 0, "left", player_id, left_scene,
                       kSceneOpLeave, sequence);
            // 跨实例切图离开旧实例：旧实例的直连会话随迁出一起销毁。
            CloseSessionAsync(leaving_session);
        },
        [req, reply_to, player_id, left_scene, sequence, owner_worker]() {
            // 本地成员已移出，但实体路由归别的 Worker：不删新 Owner 的位置、不关它的会话；
            // 回 left 让发布方结束等待（本次 leave 已被更新的 enter 接管）。
            gb::log::Info(std::source_location::current(),
                          "SceneHandlers: switch-leave unbind skipped (route moved) player={} slice={} worker={}",
                          player_id, left_scene, owner_worker);
            ReplyScene(reply_to, req, 0, "left", player_id, left_scene,
                       kSceneOpLeave, sequence);
        });
    metrics.OnLeave();
    gb::log::Info(std::source_location::current(), "SceneHandlers: switch-leave player={} left_slice={} shard={} "
             "entity_route=removed",
             player_id, left_scene, shard->ShardIndex());
}

} // namespace

SceneHandlers::SceneHandlers(std::shared_ptr<SceneShard> shard,
                             const gb::ShardSet<SceneShard>* shards,
                             size_t shard_index,
                             size_t shard_count,
                             int group,
                             int scene_instance,
                             std::string kcp_addr)
    : shard_(std::move(shard)),
      shards_(shards),
      shard_index_(shard_index),
      shard_count_(shard_count == 0 ? 1 : shard_count),
      group_(group),
      scene_instance_(scene_instance),
      kcp_addr_(std::move(kcp_addr))
{
}

void SceneHandlers::Register()
{
    auto* net = gb::NetworkManager::Instance();
    // 场景直连心跳：不同连接类型（KCP/TCP）共用协议层 ping/pong，
    // 用 ListenOption 拿 Meta 里的 user_unique_id 才能刷新对应玩家的活跃。
    net->ListenOption(
        gb::MT_Heartbeat_Ping,
        [this](const gb::SessionPtr& session, const gb::ReadBufferPtr& buffer,
               gb::Meta& meta, int /*meta_size*/, int64_t /*data_size*/) {
            OnPing(meta, session, buffer);
        },
        "Ping");

    net->Listen(
        gb::MT_Scene_ClientMsg,
        [this](const gb::Meta& meta, gb::SessionPtr session, SceneClientMessage msg) {
            OnClientMessage(meta, session, msg);
        },
        "SceneClientMessage");

    // 玩家离线通知：gate 发同组广播，本进程每个 Worker 登记一个槽位（进程级单订阅）；
    // 消息按 player_id 选片投递，处理器再按实体路由表转发到实际托管该玩家的 Worker。
    const std::string offline_subject = gb::nats::ScenePlayerOfflineSubscribeSubject(group_);
    if (!offline_subject.empty())
    {
        gb::NatsManager::Instance()->RegisterShardSlot(
            offline_subject, {}, gb::WorkerManager::Instance()->CurrentWorkerIndex(),
            [](const Meta& meta, const std::vector<uint8_t>& data) -> uint64_t {
                PlayerOfflineNotify notify;
                if (notify.ParseFromArray(data.data(), static_cast<int>(data.size())) &&
                    notify.player_id() != 0)
                    return notify.player_id();
                return meta.user_unique_id;
            },
            [this](const Meta& meta, const std::vector<uint8_t>& data,
                   const std::string& /*reply_to*/) { OnPlayerOffline(meta, data); });
        gb::log::Info(std::source_location::current(), "SceneHandlers: subscribed offline notify '{}' shard={}/{}",
                 offline_subject, shard_index_, shard_count_);
    }

    // 跨实例切图定向通道：各 scene 实例只订阅自己的 scene.switch.<id>，
    // queue 传空串走 Subscribe（不带队列组），所以发布方点名哪个实例就只有哪个处理。
    // 与 scene.switch（任意层）、离线组广播是互不重叠的地址空间。
    const std::string switch_subject = gb::nats::Instance(
        "scene", "switch", gb::config::ConfigLoader::Instance()->InstanceId());
    if (!switch_subject.empty())
    {
        gb::NatsManager::Instance()->RegisterShardTypeHandler(
            switch_subject, {}, gb::WorkerManager::Instance()->CurrentWorkerIndex(),
            static_cast<uint32_t>(gb::MT_Scene_Switch),
            [this](const Meta& meta, const std::vector<uint8_t>& data,
                   const std::string& reply_to) { OnSceneSwitch(meta, data, reply_to); },
            SceneSwitchKey);
        gb::log::Info(std::source_location::current(), "SceneHandlers: subscribed directed switch '{}' shard={}/{}",
                 switch_subject, shard_index_, shard_count_);
    }

    gb::log::Info(std::source_location::current(), "SceneHandlers: listening scene_client_msg type={} shard={}/{}",
             static_cast<uint32_t>(gb::MT_Scene_ClientMsg), shard_index_, shard_count_);
}

void SceneHandlers::OnPing(const gb::Meta& meta, const gb::SessionPtr& session,
                           const gb::ReadBufferPtr& buffer)
{
    if (!session)
        return;
    const uint64_t player_id = meta.user_unique_id;
    if (player_id == 0)
    {
        IncDropped(metrics_, "ping_player_id_required");
        return;
    }
    Ping ping;
    if (!ping.ParsePartialFromZeroCopyStream(buffer.get()))
    {
        IncDropped(metrics_, "bad_ping");
        return;
    }
    // 只有已通过 token 认证且会话匹配当前玩家连接时才续命；未认证/不在场景仍回 pong。
    // switch-enter（epoch 未知）在首包认证后这里补上权威 epoch，之后严格按 epoch 匹配。
    uint64_t epoch = 0;
    if (shard_ && SceneAuthCache::Instance().IsAuthed(session, player_id, {}, false, &epoch) &&
        shard_->MatchesOrAdoptEpoch(player_id, epoch))
        shard_->TouchPlayer(player_id, session, NowMs());

    Pong pong;
    pong.set_timestamp_ms(ping.timestamp_ms());
    gb::Meta reply;
    reply.mode           = gb::MsgMode::Msg;
    reply.user_unique_id = player_id;
    reply.type           = static_cast<uint32_t>(gb::MT_Heartbeat_Pong);
    gb::NetworkManager::Instance()->Send(session, reply, pong);
    metrics_.OnPing();
}

void SceneHandlers::Maintain(int64_t now_ms, const SceneHeartbeatPolicy& policy)
{
    if (!shard_)
        return;
    SceneAuthCache::Instance().Prune(now_ms);
    auto handle_timeout = [this](std::vector<SceneTimeoutPlayer> timed_out, const char* reason) {
        for (auto& entry : timed_out)
        {
            const uint64_t player_id = entry.player_id;
            const uint64_t scene_id  = entry.scene_id;
            gb::SessionPtr session   = entry.session;
            SceneEnterTable::Instance().EndIfCurrent(player_id, entry.enter_generation);
            const uint32_t owner_worker = static_cast<uint32_t>(shard_index_ + 1);
            gb::NetworkManager::Instance()->GetRouter().SubmitUnbindIf(
                player_id, owner_worker,
                [player_id, scene_id, session, scene_instance = scene_instance_,
                 kcp_addr = kcp_addr_]() {
                    PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                         player_id, scene_id, scene_instance, kcp_addr);
                    // 踢线后同步销毁直连会话，避免半开 KCP 连接一直占着连接数。
                    CloseSessionAsync(session);
                },
                [player_id, scene_id, owner_worker]() {
                    // 实体路由已归别的 Worker：本片只是过期副本，不能解绑新 Owner 的路由/位置/会话。
                    gb::log::Info(std::source_location::current(),
                                  "SceneHandlers: timeout unbind skipped (route moved) player={} slice={} worker={}",
                                  player_id, scene_id, owner_worker);
                });
            metrics_.OnHeartbeatTimeout(reason);
            gb::log::Warn(std::source_location::current(),
                          "SceneHandlers: player={} heartbeat timeout removed slice={} shard={} reason={}",
                          player_id, scene_id, shard_index_, reason);
        }
    };
    handle_timeout(shard_->TakeHeartbeatMissed(now_ms, policy), "heartbeat_miss");
    handle_timeout(shard_->TakeIdleExpired(now_ms, policy), "idle_timeout");
}

void SceneHandlers::OnPlayerOffline(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    PlayerOfflineNotify notify;
    if (!notify.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        IncDropped(metrics_, "bad_offline_notify");
        gb::log::Warn(std::source_location::current(), "SceneHandlers: bad PlayerOfflineNotify shard={}", shard_index_);
        return;
    }
    const uint64_t player_id = notify.player_id();
    if (player_id == 0 || meta.user_unique_id != player_id)
    {
        IncDropped(metrics_, "offline_id_mismatch");
        return;
    }
    if (group_ > 0 && notify.group() != 0 && notify.group() != group_)
    {
        IncDropped(metrics_, "offline_group_mismatch");
        return;
    }
    if (!shard_)
        return;

    // NATS 入站已由 Router 按实体路由表一次性投准场景 Owner Worker，
    // 未绑定实体的玩家消息在入口就被丢弃，这里不再做二次转发。
    if (shard_->HasPlayer(player_id))
    {
        // 只认与当前 ScenePlayer 完全一致且非 0 的登录代次：旧 gateway 的迟到离线通知
        // （旧 epoch 或 epoch==0）不能驱逐新登录/新代次的玩家；epoch==0 的 switch-enter
        // 玩家在首包认证补上权威 epoch 前由心跳/idle 超时回收。
        if (!shard_->MatchesOfflineEpoch(player_id, notify.epoch()))
        {
            IncDropped(metrics_, "offline_epoch_mismatch");
            metrics_.OnOfflineIgnored();
            gb::log::Info(std::source_location::current(),
                          "SceneHandlers: offline ignored player={} notify_epoch={} player_epoch={} shard={}",
                          player_id, notify.epoch(), shard_->EpochOf(player_id), shard_index_);
            return;
        }
        EvictOfflineLocal(metrics_, shard_, player_id, notify.reason(), scene_instance_,
                          kcp_addr_);
        return;
    }
    // 玩家不在这张场景：忽略。
    metrics_.OnOfflineIgnored();
    gb::log::Debug(std::source_location::current(), "SceneHandlers: offline ignored player={} (not in scene) shard={}",
              player_id, shard_index_);
}

void SceneHandlers::OnSceneSwitch(const gb::Meta& meta, const std::vector<uint8_t>& data,
                                  const std::string& reply_to)
{
    SceneClientMessage msg;
    if (!msg.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        IncDropped(metrics_, "bad_switch_msg");
        gb::log::Warn(std::source_location::current(), "SceneHandlers: bad SceneClientMessage on switch channel shard={}",
                 shard_index_);
        return;
    }
    const uint64_t player_id = msg.player_id();
    const uint64_t scene_id  = msg.scene_id();
    const uint32_t op        = msg.op();
    const uint64_t sequence  = msg.sequence();
    if (player_id == 0 ||
        (meta.user_unique_id != 0 && meta.user_unique_id != player_id) ||
        (op != kSceneOpEnter && op != kSceneOpLeave) ||
        (op == kSceneOpEnter && scene_id == 0))
    {
        IncDropped(metrics_, "bad_switch_req");
        ReplyScene(reply_to, meta, 4, "invalid_request", player_id, scene_id, op, sequence);
        return;
    }
    if (!shard_)
        return;

    const size_t current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();
    size_t       target_worker  = current_worker;
    if (op == kSceneOpEnter)
    {
        const uint32_t owner = gb::SliceWorkerTable::Instance().Resolve(scene_id);
        if (owner == 0)
        {
            IncDropped(metrics_, "switch_slice_worker_unavailable");
            ReplyScene(reply_to, meta, 5, "no_owner", player_id, scene_id, op, sequence);
            return;
        }
        target_worker = owner;
    }
    else if (!shard_->HasPlayer(player_id) && scene_id != 0)
    {
        // 转发/切换窗口：发布方带上旧片 ID，按归属表找到仍托管玩家的那张片。
        const uint32_t owner = gb::SliceWorkerTable::Instance().Resolve(scene_id);
        if (owner != 0)
            target_worker = owner;
    }

    std::shared_ptr<SceneShard> target_shard;
    gb::WorkerPtr               target_worker_ptr;
    if (target_worker == current_worker)
    {
        target_shard = shard_;
    }
    else
    {
        target_shard = shards_ ? shards_->AtWorkerIndex(target_worker) : nullptr;
        target_worker_ptr = gb::WorkerManager::Instance()->GetWorker(target_worker);
        if (!target_shard || !target_worker_ptr)
        {
            IncDropped(metrics_, "switch_owner_unavailable");
            ReplyScene(reply_to, meta, 6, "owner_unavailable", player_id, scene_id, op, sequence);
            return;
        }
    }

    SceneEnterTable::Ticket ticket;
    if (op == kSceneOpEnter)
    {
        // 跨实例切图请求没有客户端 token：epoch 传 0（未知），已在 SceneEnterTable 有记录时沿用。
        ticket = SceneEnterTable::Instance().Begin(player_id, static_cast<uint32_t>(target_worker), 0);
        if (ticket.generation == 0)
        {
            IncDropped(metrics_, "switch_stale_enter");
            ReplyScene(reply_to, meta, 2, "stale_enter", player_id, scene_id, op, sequence);
            return;
        }
    }

    auto dispatch = [metrics = metrics_, target_shard, shards = shards_, player_id, scene_id, op,
                     req = meta, reply_to, sequence, scene_instance = scene_instance_,
                     kcp_addr = kcp_addr_, ticket]() {
            if (op == kSceneOpEnter)
                PerformSwitchEnter(metrics, target_shard, shards, player_id, scene_id, req, reply_to,
                                   sequence, scene_instance, kcp_addr, ticket);
            else
                PerformSwitchLeave(metrics, target_shard, player_id, scene_id, req, reply_to,
                                   sequence, scene_instance, kcp_addr);
        };
    if (target_worker == current_worker)
    {
        dispatch();
        return;
    }
    const bool posted = target_worker_ptr->Post(std::move(dispatch));
    if (!posted)
    {
        IncDropped(metrics_, "switch_post_failed");
        if (op == kSceneOpEnter)
            SceneEnterTable::Instance().EndIfCurrent(player_id, ticket.generation);
    }
    metrics_.OnEnterForward();
}

void SceneHandlers::OnSceneSessionClosed(const gb::SessionPtr& session)
{
    if (!shard_ || !session)
        return;
    SceneAuthCache::Instance().Erase(session.get());
    const uint64_t player_id = shard_->FindPlayerBySession(session.get());
    if (player_id == 0)
        return;
    // 会话对象可能是被外部启动关闭（离线通知、离开场景）或异常断开：
    // 只要玩家还挂在该会话上，就按离线路径退出场景片并解绑实体路由，避免残留。
    EvictOfflineLocal(metrics_, shard_, player_id, "scene_session_closed", scene_instance_, kcp_addr_);
}

void SceneHandlers::OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                    const SceneClientMessage& msg)
{
    if (!shard_ || !session)
        return;
    const uint64_t player_id = msg.player_id();
    if (player_id == 0 || meta.user_unique_id != player_id)
    {
        IncDropped(metrics_, "player_id_mismatch");
        gb::log::Warn(std::source_location::current(), "SceneHandlers: player id mismatch meta={} body={}",
                 meta.user_unique_id, player_id);
        return;
    }
    if (msg.scene_id() == 0)
    {
        IncDropped(metrics_, "scene_id_required");
        return;
    }

    auto& auth = SceneAuthCache::Instance();
    // 已认证会话：token 必须与首包认证的一致，否则视为盗用/顶号后的旧凭据。
    uint64_t epoch = 0;
    if (auth.IsAuthed(session, player_id, msg.token(), true, &epoch))
    {
        DispatchClientMessage(meta, session, msg, epoch);
        return;
    }
    if (msg.token().empty())
    {
        IncDropped(metrics_, "missing_token");
        return;
    }
    // 未认证：向 db 校验 token 归属与有效性，通过后才允许进入/操作场景。
    const uint64_t generation = auth.BeginVerify(session, player_id);
    if (generation == 0)
    {
        IncDropped(metrics_, "auth_pending");
        return;
    }
    SessionVerifyReq vreq;
    vreq.set_token(msg.token());
    vreq.set_player_id(player_id);
    std::string body;
    if (!vreq.SerializeToString(&body))
    {
        auth.Fail(session, generation);
        IncDropped(metrics_, "verify_serialize_failed");
        return;
    }
    std::vector<uint8_t> data(body.begin(), body.end());
    gb::Meta vmeta;
    vmeta.mode           = gb::MsgMode::Msg;
    vmeta.user_unique_id = player_id;
    vmeta.type           = static_cast<uint32_t>(gb::MT_Session_Verify);
    vmeta.sequence       = msg.sequence();
    NatsManager::Instance()->AsyncRequest(gb::nats::Any("db", "req"), vmeta, data,
        [this, session, player_id, token = msg.token(), meta_copy = meta, msg_copy = msg,
         generation](
            int err, std::vector<uint8_t> reply) {
            SessionVerifyResp vr;
            if (err != NatsError::OK ||
                !vr.ParseFromArray(reply.data(), static_cast<int>(reply.size())) ||
                vr.code() != 0 || vr.player_id() != player_id)
            {
                gb::log::Warn(std::source_location::current(),
                              "SceneHandlers: session verify failed player={} code={} err={}",
                              player_id, vr.code(), err);
                // 过期回调（会话已关闭/条目已被新重试替换）不得删除当前条目或关闭会话。
                if (SceneAuthCache::Instance().Fail(session, generation))
                {
                    IncDropped(metrics_, "auth_failed");
                    CloseSessionAsync(session);
                }
                return;
            }
            // epoch 来自 db 当前登录路由，scene 以它为准；Commit 失败说明回调已过期或会话已关闭。
            const uint64_t epoch = vr.epoch();
            if (!SceneAuthCache::Instance().Commit(session, player_id, token, epoch, generation))
            {
                gb::log::Debug(std::source_location::current(),
                               "SceneHandlers: stale verify callback ignored player={} generation={}",
                               player_id, generation);
                return;
            }
            if (session->is_closed())
            {
                SceneAuthCache::Instance().Erase(session.get());
                return;
            }
            DispatchClientMessage(meta_copy, session, msg_copy, epoch);
        });
}

void SceneHandlers::DispatchClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                          const SceneClientMessage& msg, uint64_t epoch)
{
    if (!session || session->is_closed())
        return;
    switch (msg.op())
    {
        case kSceneOpEnter:
            OnEnter(meta, session, msg, epoch);
            break;
        case kSceneOpLeave:
            OnLeave(meta, session, msg, epoch);
            break;
        case kSceneOpAction:
            OnAction(meta, session, msg, epoch);
            break;
        default:
            IncDropped(metrics_, "unknown_op");
            gb::log::Warn(std::source_location::current(), "SceneHandlers: unknown op={} player={}",
                          msg.op(), msg.player_id());
            break;
    }
}

void SceneHandlers::OnEnter(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg, uint64_t epoch)
{
    const uint64_t player_id = msg.player_id();
    const uint64_t scene_id  = msg.scene_id();

    // 客户端直连后第一次进入场景片会携带 slice_id：查（必要时登记）片 → Worker
    // 全局映射表，得到该片托管的 Owner Worker；之后一律按表寻址，不再隐式取模。
    const uint32_t owner_worker = gb::SliceWorkerTable::Instance().Resolve(scene_id);
    if (owner_worker == 0)
    {
        IncDropped(metrics_, "slice_worker_unavailable");
        gb::log::Warn(std::source_location::current(), "SceneHandlers: no worker for slice={} player={}", scene_id, player_id);
        return;
    }
    const size_t current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (current_worker == owner_worker)
    {
        const auto ticket = SceneEnterTable::Instance().Begin(player_id, owner_worker, epoch);
        if (ticket.generation == 0)
        {
            IncDropped(metrics_, "stale_enter_epoch");
            gb::log::Warn(std::source_location::current(),
                          "SceneHandlers: stale enter epoch dropped player={} slice={} epoch={}",
                          player_id, scene_id, epoch);
            return;
        }
        PerformEnter(metrics_, shard_, shards_, player_id, scene_id, session, msg.sequence(),
                     scene_instance_, kcp_addr_, ticket);
        return;
    }

    // 不是目标场景 Owner：先确认目标 Worker/分片可用，再登记进入代次并清理本片旧副本，
    // 最后把本次票据投到目标 Owner 执行；目标 Worker 会再校验票据是否仍是最新代次。
    const size_t owner_shard = static_cast<size_t>(owner_worker - 1);
    auto target_shard = shards_ ? shards_->At(owner_shard) : nullptr;
    auto target_worker = gb::WorkerManager::Instance()->GetWorker(owner_worker);
    if (!target_shard || !target_worker)
    {
        IncDropped(metrics_, "owner_unavailable");
        gb::log::Error(std::source_location::current(), "SceneHandlers: owner unavailable scene={} worker={} shard={} player={}",
                  scene_id, owner_worker, owner_shard, player_id);
        return;
    }

    // 防御：本片若托管着更高登录代次的玩家，旧登录的迟到 enter 不能覆盖/摘掉它。
    if (shard_->HasPlayer(player_id))
    {
        const uint64_t current_epoch = shard_->EpochOf(player_id);
        if (current_epoch != 0 && epoch != 0 && epoch < current_epoch)
        {
            IncDropped(metrics_, "stale_enter_epoch");
            gb::log::Warn(std::source_location::current(),
                          "SceneHandlers: stale enter epoch dropped player={} slice={} epoch={} current_epoch={}",
                          player_id, scene_id, epoch, current_epoch);
            return;
        }
    }

    const auto ticket = SceneEnterTable::Instance().Begin(player_id, owner_worker, epoch);
    if (ticket.generation == 0)
    {
        IncDropped(metrics_, "stale_enter_epoch");
        gb::log::Warn(std::source_location::current(),
                      "SceneHandlers: stale enter epoch dropped player={} slice={} epoch={}",
                      player_id, scene_id, epoch);
        return;
    }

    // 本片若还托管着该玩家的旧副本（切场景/并发 enter），只按进入代次清理：更新代次的副本不动。
    // 过渡期仍按旧绑定落到本片的场景消息会因不在场景而被丢弃，避免串图。
    uint64_t old_scene = 0;
    gb::SessionPtr old_session;
    if (shard_->EvictStaleCopy(player_id, ticket.generation, &old_scene, &old_session))
    {
        if (old_scene != 0)
            shard_->DestroySceneIfEmpty(old_scene);
        // 旧副本的直连会话若与本次 enter 的会话不同（重新登录换了新连接），关闭旧会话。
        if (old_session && old_session != session)
            CloseSessionAsync(old_session);
    }

    const bool posted = target_worker->Post(
        [metrics = metrics_, target_shard, shards = shards_, player_id, scene_id, session,
         sequence = msg.sequence(), scene_instance = scene_instance_,
         kcp_addr = kcp_addr_, ticket]() {
            PerformEnter(metrics, target_shard, shards, player_id, scene_id, session, sequence,
                         scene_instance, kcp_addr, ticket);
        });
    if (!posted)
    {
        IncDropped(metrics_, "post_failed");
        SceneEnterTable::Instance().EndIfCurrent(player_id, ticket.generation);
    }
    metrics_.OnEnterForward();
}

void SceneHandlers::OnLeave(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg, uint64_t epoch)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (shard_->HasPlayer(player_id))
    {
        PerformLeave(metrics_, shard_, shard_count_, player_id, scene_id, session,
                     msg.sequence(), scene_instance_, kcp_addr_, epoch);
        return;
    }

    // 不在本片：若实体路由仍绑在别的 Worker（例如转发/切换窗口），转到绑定 Worker 处理
    const uint32_t bound = gb::NetworkManager::Instance()->GetRouter().LookupEntityWorker(player_id);
    if (bound != gb::LockFreeRouteTable::kInvalidWorker &&
        bound != 0 && bound != current_worker)
    {
        auto target_shard  = shards_ ? shards_->AtWorkerIndex(bound) : nullptr;
        auto target_worker = gb::WorkerManager::Instance()->GetWorker(bound);
        if (target_shard && target_worker)
        {
            const bool posted = target_worker->Post(
                [metrics = metrics_, target_shard, count = shard_count_, player_id, scene_id, session,
                 sequence = msg.sequence(), scene_instance = scene_instance_,
                 kcp_addr = kcp_addr_, epoch]() {
                    PerformLeave(metrics, target_shard, count, player_id, scene_id, session,
                                 sequence, scene_instance, kcp_addr, epoch);
                });
            if (posted)
                return;
        }
    }
    SendSceneReply(session, 1, "not_in_scene", player_id, scene_id, kSceneOpLeave, "",
                   msg.sequence());
}

void SceneHandlers::OnAction(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                             const SceneClientMessage& msg, uint64_t epoch)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (shard_->InScene(player_id, scene_id))
    {
        PerformAction(metrics_, shard_, player_id, scene_id, msg.payload(), session, msg.sequence(),
                      epoch);
        return;
    }

    // 兜底/路由切换窗口：按实体表找当前绑定的 Worker 转发
    const uint32_t bound = gb::NetworkManager::Instance()->GetRouter().LookupEntityWorker(player_id);
    if (bound != gb::LockFreeRouteTable::kInvalidWorker &&
        bound != 0 && bound != current_worker)
    {
        auto target_shard  = shards_ ? shards_->AtWorkerIndex(bound) : nullptr;
        auto target_worker = gb::WorkerManager::Instance()->GetWorker(bound);
        if (target_shard && target_worker)
        {
            const bool posted = target_worker->Post(
                [metrics = metrics_, target_shard, player_id, scene_id, payload = msg.payload(), session,
                 sequence = msg.sequence(), epoch]() {
                    PerformAction(metrics, target_shard, player_id, scene_id, payload, session,
                                  sequence, epoch);
                });
            if (posted)
                return;
        }
    }
    IncDropped(metrics_, "scene_mismatch");
    SendSceneReply(session, 2, "not_in_scene", player_id, scene_id, kSceneOpAction, "",
                   msg.sequence());
}

} // namespace gb::scene
