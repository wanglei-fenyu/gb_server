#include "scene_handlers.h"

#include "protobuf/msg.pb.h"

#include "log/log.h"
#include "middleware/nats/nats_manager.h"
#include "misc/nats_subject.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "network/router/router.h"
#include "observability/metrics.h"
#include "worker/worker_manager.h"

#include <chrono>
#include <string>
#include <utility>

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

void IncDropped(const char* reason)
{
    gb::metrics::Registry::Instance().Inc("gb_scene_msg_dropped_total", {{"reason", reason}});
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

/// 把回包投回指定 Worker 线程执行（业务回包保持在线程归属内）。
void PostReplyToWorker(size_t worker_index,
                       const gb::SessionPtr& session,
                       int32_t code,
                       std::string message,
                       uint64_t player_id,
                       uint64_t scene_id,
                       uint32_t op,
                       std::string payload,
                       uint64_t sequence)
{
    auto worker = gb::WorkerManager::Instance()->GetWorker(worker_index);
    if (!worker)
        return;
    const bool posted = worker->Post(
        [session, code, message = std::move(message), player_id, scene_id, op,
         payload = std::move(payload), sequence]() {
            SendSceneReply(session, code, message, player_id, scene_id, op, payload, sequence);
        });
    if (!posted)
        LOG_WARN("SceneHandlers: reply post failed worker={}", worker_index);
}

/// 在场景 Owner Worker 上执行：加入场景 → 提交实体绑定 → 生效后回 ack。
void PerformEnter(const std::shared_ptr<SceneShard>& shard,
                  size_t shard_count,
                  uint64_t player_id,
                  uint64_t scene_id,
                  const gb::SessionPtr& session,
                  uint64_t sequence)
{
    if (!shard)
        return;
    if (!shard->OwnsScene(scene_id))
    {
        LOG_ERROR("SceneHandlers: shard {} does not own scene {} (player={})",
                  shard->ShardIndex(), scene_id, player_id);
        IncDropped("wrong_owner");
        return;
    }

    const uint64_t old_scene = shard->Enter(player_id, scene_id, session, NowMs());
    if (old_scene != 0 && old_scene != scene_id)
        shard->DestroySceneIfEmpty(old_scene);

    const uint32_t owner_worker = SceneShard::OwnerWorkerOf(scene_id, shard_count);
    gb::NetworkManager::Instance()->GetRouter().SubmitBindSingle(
        player_id, owner_worker,
        [owner_worker, player_id, scene_id, session, sequence]() {
            PostReplyToWorker(owner_worker, session, 0, "entered", player_id, scene_id,
                              kSceneOpEnter, "", sequence);
        });
    gb::metrics::Registry::Instance().Inc("gb_scene_enter_total");
    LOG_INFO("SceneHandlers: player={} enter scene={} owner_worker={} prev_scene={} shard={}",
             player_id, scene_id, owner_worker, old_scene, shard->ShardIndex());
}

/// 在场景 Owner Worker 上执行：移出场景 → 提交解绑 → 生效后回 ack。
void PerformLeave(const std::shared_ptr<SceneShard>& shard,
                  size_t shard_count,
                  uint64_t player_id,
                  uint64_t scene_id,
                  const gb::SessionPtr& session,
                  uint64_t sequence)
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
        IncDropped("leave_scene_mismatch");
        return;
    }

    uint64_t left_scene = 0;
    shard->Leave(player_id, &left_scene);
    if (left_scene != 0)
        shard->DestroySceneIfEmpty(left_scene);

    const uint32_t owner_worker = static_cast<uint32_t>(shard->ShardIndex() + 1);
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(
        player_id,
        [owner_worker, player_id, left_scene, session, sequence]() {
            PostReplyToWorker(owner_worker, session, 0, "left", player_id, left_scene,
                              kSceneOpLeave, "", sequence);
        });
    gb::metrics::Registry::Instance().Inc("gb_scene_leave_total");
    LOG_INFO("SceneHandlers: player={} leave scene={} shard={}", player_id, left_scene,
             shard->ShardIndex());
    (void)shard_count;
}

/// 在场景 Owner Worker 上执行：场景内动作广播给同场景全部玩家（含自己）。
void PerformAction(const std::shared_ptr<SceneShard>& shard,
                   uint64_t player_id,
                   uint64_t scene_id,
                   const std::string& payload,
                   const gb::SessionPtr& session,
                   uint64_t sequence)
{
    if (!shard)
        return;
    if (!shard->InScene(player_id, scene_id))
    {
        IncDropped("scene_mismatch");
        SendSceneReply(session, 2, "not_in_scene", player_id, scene_id, kSceneOpAction,
                       "", sequence);
        return;
    }
    shard->SetSession(player_id, session);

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
    gb::metrics::Registry::Instance().Inc("gb_scene_action_total");
    LOG_DEBUG("SceneHandlers: action scene={} from={} targets={}", scene_id, player_id,
              targets);
}

/// 在持有该玩家的分片 Worker 上执行：移出场景 + 回收空场景 + 提交解绑。
void EvictOfflineLocal(const std::shared_ptr<SceneShard>& shard, uint64_t player_id,
                       const std::string& reason)
{
    if (!shard)
        return;
    uint64_t left_scene = 0;
    if (!shard->EvictPlayer(player_id, &left_scene))
    {
        gb::metrics::Registry::Instance().Inc("gb_scene_offline_ignored_total");
        LOG_DEBUG("SceneHandlers: offline ignored player={} (not in scene) shard={}",
                  player_id, shard->ShardIndex());
        return;
    }
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(player_id);
    gb::metrics::Registry::Instance().Inc("gb_scene_offline_removed_total");
    LOG_INFO("SceneHandlers: player={} offline removed scene={} shard={} reason={}",
             player_id, left_scene, shard->ShardIndex(), reason);
}

} // namespace

SceneHandlers::SceneHandlers(std::shared_ptr<SceneShard> shard,
                             const gb::ShardSet<SceneShard>* shards,
                             size_t shard_index,
                             size_t shard_count,
                             int group)
    : shard_(std::move(shard)),
      shards_(shards),
      shard_index_(shard_index),
      shard_count_(shard_count == 0 ? 1 : shard_count),
      group_(group)
{
}

void SceneHandlers::Register()
{
    gb::NetworkManager::Instance()->Listen(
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
        LOG_INFO("SceneHandlers: subscribed offline notify '{}' shard={}/{}",
                 offline_subject, shard_index_, shard_count_);
    }

    LOG_INFO("SceneHandlers: listening scene_client_msg type={} shard={}/{}",
             static_cast<uint32_t>(gb::MT_Scene_ClientMsg), shard_index_, shard_count_);
}

void SceneHandlers::OnPlayerOffline(const gb::Meta& meta, const std::vector<uint8_t>& data)
{
    PlayerOfflineNotify notify;
    if (!notify.ParseFromArray(data.data(), static_cast<int>(data.size())))
    {
        IncDropped("bad_offline_notify");
        LOG_WARN("SceneHandlers: bad PlayerOfflineNotify shard={}", shard_index_);
        return;
    }
    const uint64_t player_id = notify.player_id();
    if (player_id == 0 || meta.user_unique_id != player_id)
    {
        IncDropped("offline_id_mismatch");
        return;
    }
    if (group_ > 0 && notify.group() != 0 && notify.group() != group_)
    {
        IncDropped("offline_group_mismatch");
        return;
    }
    if (!shard_)
        return;

    const size_t current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();
    if (shard_->HasPlayer(player_id))
    {
        EvictOfflineLocal(shard_, player_id, notify.reason());
        return;
    }

    // 玩家由实体路由表绑定到场景 Owner Worker：不是本片就按绑定转发过去
    const uint32_t bound = gb::NetworkManager::Instance()
                               ->GetRouter()
                               .GetEntityRouteTable()
                               .Lookup(player_id);
    if (bound != gb::LockFreeRouteTable::kInvalidWorker && bound != 0 &&
        bound != current_worker)
    {
        auto target_shard  = shards_ ? shards_->AtWorkerIndex(bound) : nullptr;
        auto target_worker = gb::WorkerManager::Instance()->GetWorker(bound);
        if (target_shard && target_worker)
        {
            const bool posted =
                target_worker->Post([target_shard, player_id, reason = notify.reason()]() {
                    EvictOfflineLocal(target_shard, player_id, reason);
                });
            if (posted)
                return;
        }
    }
    // 未绑定或不在任何场景：玩家没进场景，忽略。
    gb::metrics::Registry::Instance().Inc("gb_scene_offline_ignored_total");
    LOG_DEBUG("SceneHandlers: offline ignored player={} (not in scene) shard={}",
              player_id, shard_index_);
}

void SceneHandlers::OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                    const SceneClientMessage& msg)
{
    if (!shard_)
        return;
    const uint64_t player_id = msg.player_id();
    if (player_id == 0 || meta.user_unique_id != player_id)
    {
        IncDropped("player_id_mismatch");
        LOG_WARN("SceneHandlers: player id mismatch meta={} body={}",
                 meta.user_unique_id, player_id);
        return;
    }
    if (msg.scene_id() == 0)
    {
        IncDropped("scene_id_required");
        return;
    }

    switch (msg.op())
    {
        case kSceneOpEnter:
            OnEnter(meta, session, msg);
            break;
        case kSceneOpLeave:
            OnLeave(meta, session, msg);
            break;
        case kSceneOpAction:
            OnAction(meta, session, msg);
            break;
        default:
            IncDropped("unknown_op");
            LOG_WARN("SceneHandlers: unknown op={} player={}", msg.op(), player_id);
            break;
    }
}

void SceneHandlers::OnEnter(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const uint32_t owner_worker   = SceneShard::OwnerWorkerOf(scene_id, shard_count_);
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (current_worker == owner_worker)
    {
        PerformEnter(shard_, shard_count_, player_id, scene_id, session, msg.sequence());
        return;
    }

    // 不是目标场景 Owner：若当前片正好托管着玩家旧场景（切场景），先摘掉本地旧成员；
    // 过渡期仍按旧绑定落到本片的场景消息会因不在场景而被丢弃，避免串图。
    uint64_t old_scene = 0;
    if (shard_->HasPlayer(player_id))
    {
        shard_->Leave(player_id, &old_scene);
        if (old_scene != 0)
            shard_->DestroySceneIfEmpty(old_scene);
    }

    const size_t owner_shard = SceneShard::OwnerShardOf(scene_id, shard_count_);
    auto target_shard = shards_ ? shards_->At(owner_shard) : nullptr;
    auto target_worker = gb::WorkerManager::Instance()->GetWorker(owner_worker);
    if (!target_shard || !target_worker)
    {
        IncDropped("owner_unavailable");
        LOG_ERROR("SceneHandlers: owner unavailable scene={} worker={} shard={} player={}",
                  scene_id, owner_worker, owner_shard, player_id);
        return;
    }

    const bool posted = target_worker->Post(
        [target_shard, count = shard_count_, player_id, scene_id, session,
         sequence = msg.sequence()]() {
            PerformEnter(target_shard, count, player_id, scene_id, session, sequence);
        });
    if (!posted)
        IncDropped("post_failed");
    gb::metrics::Registry::Instance().Inc("gb_scene_enter_forward_total");
}

void SceneHandlers::OnLeave(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (shard_->HasPlayer(player_id))
    {
        PerformLeave(shard_, shard_count_, player_id, scene_id, session, msg.sequence());
        return;
    }

    // 不在本片：若实体路由仍绑在别的 Worker（例如转发/切换窗口），转到绑定 Worker 处理
    const uint32_t bound = gb::NetworkManager::Instance()->GetRouter().GetEntityRouteTable().Lookup(player_id);
    if (bound != gb::LockFreeRouteTable::kInvalidWorker &&
        bound != 0 && bound != current_worker)
    {
        auto target_shard  = shards_ ? shards_->AtWorkerIndex(bound) : nullptr;
        auto target_worker = gb::WorkerManager::Instance()->GetWorker(bound);
        if (target_shard && target_worker)
        {
            const bool posted = target_worker->Post(
                [target_shard, count = shard_count_, player_id, scene_id, session,
                 sequence = msg.sequence()]() {
                    PerformLeave(target_shard, count, player_id, scene_id, session, sequence);
                });
            if (posted)
                return;
        }
    }
    SendSceneReply(session, 1, "not_in_scene", player_id, scene_id, kSceneOpLeave, "",
                   msg.sequence());
}

void SceneHandlers::OnAction(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                             const SceneClientMessage& msg)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (shard_->InScene(player_id, scene_id))
    {
        PerformAction(shard_, player_id, scene_id, msg.payload(), session, msg.sequence());
        return;
    }

    // 兜底/路由切换窗口：按实体表找当前绑定的 Worker 转发
    const uint32_t bound = gb::NetworkManager::Instance()->GetRouter().GetEntityRouteTable().Lookup(player_id);
    if (bound != gb::LockFreeRouteTable::kInvalidWorker &&
        bound != 0 && bound != current_worker)
    {
        auto target_shard  = shards_ ? shards_->AtWorkerIndex(bound) : nullptr;
        auto target_worker = gb::WorkerManager::Instance()->GetWorker(bound);
        if (target_shard && target_worker)
        {
            const bool posted = target_worker->Post(
                [target_shard, player_id, scene_id, payload = msg.payload(), session,
                 sequence = msg.sequence()]() {
                    PerformAction(target_shard, player_id, scene_id, payload, session, sequence);
                });
            if (posted)
                return;
        }
    }
    IncDropped("scene_mismatch");
    SendSceneReply(session, 2, "not_in_scene", player_id, scene_id, kSceneOpAction, "",
                   msg.sequence());
}

} // namespace gb::scene
