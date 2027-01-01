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
#include <array>
#include <unordered_map>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.server.scene.app;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.security;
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

/// 直连会话认证缓存（进程级、多 Worker 共享，按 KCP 会话对象索引）：
///   - 首包携带登录 token 向 db 校验（格式 + Redis 会话 + 顶号/登出/过期 + 归属玩家）；
///   - 校验通过后记录 session -> (player_id, token)，后续消息只比对缓存与 token，不再每包查库；
///   - 会话关闭/校验失败即删除；条目记录 weak_ptr，防止会话对象地址复用后误认。
class SceneAuthCache
{
public:
    static SceneAuthCache& Instance()
    {
        static SceneAuthCache inst;
        return inst;
    }

    /// 已认证且 token 一致（check_token=true）或仅校验会话归属（心跳等无 token 消息）。
    bool IsAuthed(const gb::SessionPtr& session, uint64_t player_id,
                  const std::string& token, bool check_token)
    {
        if (!session)
            return false;
        auto& shard = ShardFor(session.get());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto& entries = shard.entries;
        auto  it      = entries.find(session.get());
        if (it == entries.end())
            return false;
        auto locked = it->second.session.lock();
        if (!locked || locked != session)
        {
            entries.erase(it);
            return false;
        }
        if (it->second.pending || it->second.player_id != player_id)
            return false;
        if (check_token && !gb::security::ConstantTimeEquals(it->second.token, token))
            return false;
        it->second.touched_ms = NowMs();
        return true;
    }

    /// 标记该会话正在校验（防同一连接并发首包重复请求 db）；已有在途校验返回 false。
    bool BeginVerify(const gb::SessionPtr& session, uint64_t player_id)
    {
        if (!session)
            return false;
        auto& shard = ShardFor(session.get());
        std::lock_guard<std::mutex> lock(shard.mutex);
        const int64_t now = NowMs();
        auto& e = shard.entries[session.get()];
        if (e.pending && now - e.pending_ms < kPendingTimeoutMs)
            return false;
        e.session    = session;
        e.player_id  = player_id;
        e.pending    = true;
        e.pending_ms = now;
        return true;
    }

    void Commit(const gb::SessionPtr& session, uint64_t player_id, const std::string& token)
    {
        if (!session)
            return;
        auto& shard = ShardFor(session.get());
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto& e         = shard.entries[session.get()];
        e.session        = session;
        e.player_id      = player_id;
        e.token          = token;
        e.pending        = false;
        e.pending_ms     = 0;
        e.verified_ms    = NowMs();
        e.touched_ms     = e.verified_ms;
    }

    void Fail(const gb::SessionPtr& session)
    {
        if (!session)
            return;
        auto& shard = ShardFor(session.get());
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.entries.erase(session.get());
    }

    void Erase(const gb::Session* session)
    {
        if (!session)
            return;
        auto& shard = ShardFor(session);
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.entries.erase(session);
    }

    void Prune(int64_t now_ms)
    {
        for (auto& shard : shards_)
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            for (auto it = shard.entries.begin(); it != shard.entries.end();)
            {
                const auto& e = it->second;
                if (e.session.expired() || (e.verified_ms > 0 && now_ms - e.touched_ms > kEntryTtlMs))
                    it = shard.entries.erase(it);
                else
                    ++it;
            }
        }
    }

private:
    static constexpr size_t  kShardCount        = 64;
    static constexpr int64_t kPendingTimeoutMs  = 5000;
    static constexpr int64_t kEntryTtlMs        = 3600 * 1000;

    struct Entry
    {
        std::weak_ptr<gb::Session> session;
        uint64_t                   player_id{0};
        std::string                token;
        bool                       pending{false};
        int64_t                    pending_ms{0};
        int64_t                    verified_ms{0};
        int64_t                    touched_ms{0};
    };

    struct Shard
    {
        std::mutex                                   mutex;
        std::unordered_map<const gb::Session*, Entry> entries;
    };

    Shard& ShardFor(const gb::Session* session)
    {
        const uintptr_t raw = reinterpret_cast<uintptr_t>(session);
        return shards_[(raw >> 4) & (kShardCount - 1)];
    }

    std::array<Shard, kShardCount> shards_;
};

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

/// 在场景片 Owner Worker 上执行：加入片（搬家）→ 注册玩家实体路由 → 生效后回 ack。
/// 片的 Owner Worker 一律查 SliceWorkerTable 全局映射表，不再按 scene_id 隐式取模。
void PerformEnter(const gb::metrics::SceneMetrics& metrics,
                  const std::shared_ptr<SceneShard>& shard,
                  uint64_t player_id,
                  uint64_t scene_id,
                  const gb::SessionPtr& session,
                  uint64_t sequence,
                  int scene_instance,
                  const std::string& kcp_addr)
{
    if (!shard)
        return;
    const uint32_t owner_worker = gb::SliceWorkerTable::Instance().Resolve(scene_id);
    if (owner_worker == 0 || !shard->OwnsWorker(owner_worker))
    {
        gb::log::Error(std::source_location::current(), "SceneHandlers: shard {} does not own slice {} (player={} owner_worker={})",
                  shard->ShardIndex(), scene_id, player_id, owner_worker);
        IncDropped(metrics, "wrong_owner");
        return;
    }

    const uint64_t old_scene = shard->Enter(player_id, scene_id, session, NowMs());
    if (old_scene != 0 && old_scene != scene_id)
        shard->DestroySceneIfEmpty(old_scene);

    // 搬完家注册到对应的实体路由表（player_id -> worker）；绑定在快照发布后生效，
    // 之后再回 ack，避免后续消息在绑定生效前被 Router 按「未绑定」丢弃。
    gb::NetworkManager::Instance()->GetRouter().SubmitBindSingle(
        player_id, owner_worker,
        [owner_worker, player_id, scene_id, session, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            // 进入成功：覆盖写玩家场景位置（<cluster>:player_scene:<player_id>）
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Bind),
                                 player_id, scene_id, scene_instance, kcp_addr);
            PostReplyToWorker(owner_worker, session, 0, "entered", player_id, scene_id,
                              kSceneOpEnter, "", sequence);
        });
    metrics.OnEnter();
    gb::log::Info(std::source_location::current(), "SceneHandlers: player={} enter slice={} owner_worker={} prev_slice={} shard={} "
             "entity_route=registered",
             player_id, scene_id, owner_worker, old_scene, shard->ShardIndex());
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
                  const std::string& kcp_addr)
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

    uint64_t left_scene = 0;
    gb::SessionPtr leaving_session;
    shard->Leave(player_id, &left_scene, &leaving_session);
    if (left_scene != 0)
        shard->DestroySceneIfEmpty(left_scene);

    const uint32_t owner_worker = static_cast<uint32_t>(shard->ShardIndex() + 1);
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(
        player_id,
        [owner_worker, player_id, left_scene, session, leaving_session, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            // 条件删除玩家场景位置：仅当记录的 scene_instance + slice_id 与本次一致才删
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            // 退出场景片同时销毁该玩家的直连会话（回包发出后再关，见 PostReplyToWorker）。
            PostReplyToWorker(owner_worker, session, 0, "left", player_id, left_scene,
                              kSceneOpLeave, "", sequence, leaving_session);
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
                   uint64_t sequence)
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
    uint64_t left_scene = 0;
    gb::SessionPtr offline_session;
    if (!shard->EvictPlayer(player_id, &left_scene, &offline_session))
    {
        metrics.OnOfflineIgnored();
        gb::log::Debug(std::source_location::current(), "SceneHandlers: offline ignored player={} (not in scene) shard={}",
                  player_id, shard->ShardIndex());
        return;
    }
    // 玩家离线：删除实体路由表项（player_id -> worker）。片归属是长期业务状态，
    // 保留在 SliceWorkerTable 里，避免后续玩家进同一片时片在 Worker 间漂移。
    gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(
        player_id,
        [player_id, left_scene, scene_instance, kcp_addr, offline_session]() {
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            // 离线/断线同步销毁该玩家的场景直连会话，否则 KCP 无连接关闭语义会永久占着连接数。
            CloseSessionAsync(offline_session);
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
                        uint64_t player_id, uint64_t scene_id,
                        const gb::Meta& req, const std::string& reply_to,
                        uint64_t sequence, int scene_instance,
                        const std::string& kcp_addr)
{
    if (!shard)
        return;
    const uint32_t owner_worker = gb::SliceWorkerTable::Instance().Resolve(scene_id);
    if (owner_worker == 0 || !shard->OwnsWorker(owner_worker))
    {
        gb::log::Error(std::source_location::current(), "SceneHandlers: switch shard {} does not own slice {} (player={} owner={})",
                  shard->ShardIndex(), scene_id, player_id, owner_worker);
        metrics.OnDropped("switch_wrong_owner");
        ReplyScene(reply_to, req, 3, "wrong_owner", player_id, scene_id, kSceneOpEnter, sequence);
        return;
    }

    // 定向请求没有客户端会话：玩家随后按 game 下发的 kcp_addr 直连本实例，
    // 直连首包会由 SceneShard::SetSession 把下行连接补上。
    const uint64_t old_scene = shard->Enter(player_id, scene_id, gb::SessionPtr{}, NowMs());
    if (old_scene != 0 && old_scene != scene_id)
        shard->DestroySceneIfEmpty(old_scene);

    gb::NetworkManager::Instance()->GetRouter().SubmitBindSingle(
        player_id, owner_worker,
        [req, reply_to, player_id, scene_id, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Bind),
                                 player_id, scene_id, scene_instance, kcp_addr);
            ReplyScene(reply_to, req, 0, "switched", player_id, scene_id,
                       kSceneOpEnter, sequence);
        });
    metrics.OnEnter();
    gb::log::Info(std::source_location::current(), "SceneHandlers: switch-enter player={} slice={} owner_worker={} prev_slice={} "
             "shard={} entity_route=registered",
             player_id, scene_id, owner_worker, old_scene, shard->ShardIndex());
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
    shard->Leave(player_id, &left_scene, &leaving_session);
    if (left_scene != 0)
        shard->DestroySceneIfEmpty(left_scene);

    gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(
        player_id,
        [req, reply_to, player_id, left_scene, leaving_session, sequence, scene_instance,
         kcp_addr = kcp_addr]() {
            PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                 player_id, left_scene, scene_instance, kcp_addr);
            ReplyScene(reply_to, req, 0, "left", player_id, left_scene,
                       kSceneOpLeave, sequence);
            // 跨实例切图离开旧实例：旧实例的直连会话随迁出一起销毁。
            CloseSessionAsync(leaving_session);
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
    if (shard_ && SceneAuthCache::Instance().IsAuthed(session, player_id, {}, false))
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
            gb::NetworkManager::Instance()->GetRouter().SubmitUnbind(
                player_id,
                [player_id, scene_id, session, scene_instance = scene_instance_,
                 kcp_addr = kcp_addr_]() {
                    PublishScenePresence(static_cast<uint32_t>(gb::MT_Scene_Presence_Unbind),
                                         player_id, scene_id, scene_instance, kcp_addr);
                    // 踢线后同步销毁直连会话，避免半开 KCP 连接一直占着连接数。
                    CloseSessionAsync(session);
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

    if (target_worker == current_worker)
    {
        if (op == kSceneOpEnter)
            PerformSwitchEnter(metrics_, shard_, player_id, scene_id, meta, reply_to, sequence,
                               scene_instance_, kcp_addr_);
        else
            PerformSwitchLeave(metrics_, shard_, player_id, scene_id, meta, reply_to, sequence,
                               scene_instance_, kcp_addr_);
        return;
    }

    auto target_shard = shards_ ? shards_->AtWorkerIndex(target_worker) : nullptr;
    auto target_worker_ptr = gb::WorkerManager::Instance()->GetWorker(target_worker);
    if (!target_shard || !target_worker_ptr)
    {
        IncDropped(metrics_, "switch_owner_unavailable");
        ReplyScene(reply_to, meta, 6, "owner_unavailable", player_id, scene_id, op, sequence);
        return;
    }
    const bool posted = target_worker_ptr->Post(
        [metrics = metrics_, target_shard, player_id, scene_id, op, req = meta,
         reply_to, sequence, scene_instance = scene_instance_, kcp_addr = kcp_addr_]() {
            if (op == kSceneOpEnter)
                PerformSwitchEnter(metrics, target_shard, player_id, scene_id, req, reply_to,
                                   sequence, scene_instance, kcp_addr);
            else
                PerformSwitchLeave(metrics, target_shard, player_id, scene_id, req, reply_to,
                                   sequence, scene_instance, kcp_addr);
        });
    if (!posted)
        IncDropped(metrics_, "switch_post_failed");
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
    if (auth.IsAuthed(session, player_id, msg.token(), true))
    {
        DispatchClientMessage(meta, session, msg);
        return;
    }
    if (msg.token().empty())
    {
        IncDropped(metrics_, "missing_token");
        return;
    }
    // 未认证：向 db 校验 token 归属与有效性，通过后才允许进入/操作场景。
    if (!auth.BeginVerify(session, player_id))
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
        auth.Fail(session);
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
        [this, session, player_id, token = msg.token(), meta_copy = meta, msg_copy = msg](
            int err, std::vector<uint8_t> reply) {
            SessionVerifyResp vr;
            if (err != NatsError::OK ||
                !vr.ParseFromArray(reply.data(), static_cast<int>(reply.size())) ||
                vr.code() != 0 || vr.player_id() != player_id)
            {
                gb::log::Warn(std::source_location::current(),
                              "SceneHandlers: session verify failed player={} code={} err={}",
                              player_id, vr.code(), err);
                SceneAuthCache::Instance().Fail(session);
                IncDropped(metrics_, "auth_failed");
                CloseSessionAsync(session);
                return;
            }
            SceneAuthCache::Instance().Commit(session, player_id, token);
            DispatchClientMessage(meta_copy, session, msg_copy);
        });
}

void SceneHandlers::DispatchClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                                          const SceneClientMessage& msg)
{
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
            IncDropped(metrics_, "unknown_op");
            gb::log::Warn(std::source_location::current(), "SceneHandlers: unknown op={} player={}",
                          msg.op(), msg.player_id());
            break;
    }
}

void SceneHandlers::OnEnter(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg)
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
        PerformEnter(metrics_, shard_, player_id, scene_id, session, msg.sequence(),
                     scene_instance_, kcp_addr_);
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

    const bool posted = target_worker->Post(
        [metrics = metrics_, target_shard, player_id, scene_id, session,
         sequence = msg.sequence(), scene_instance = scene_instance_,
         kcp_addr = kcp_addr_]() {
            PerformEnter(metrics, target_shard, player_id, scene_id, session, sequence,
                         scene_instance, kcp_addr);
        });
    if (!posted)
        IncDropped(metrics_, "post_failed");
    metrics_.OnEnterForward();
}

void SceneHandlers::OnLeave(const gb::Meta& /*meta*/, const gb::SessionPtr& session,
                            const SceneClientMessage& msg)
{
    const uint64_t player_id      = msg.player_id();
    const uint64_t scene_id       = msg.scene_id();
    const size_t   current_worker = gb::WorkerManager::Instance()->CurrentWorkerIndex();

    if (shard_->HasPlayer(player_id))
    {
        PerformLeave(metrics_, shard_, shard_count_, player_id, scene_id, session,
                     msg.sequence(), scene_instance_, kcp_addr_);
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
                [metrics = metrics_, target_shard, count = shard_count_, player_id, scene_id, session,
                 sequence = msg.sequence(), scene_instance = scene_instance_,
                 kcp_addr = kcp_addr_]() {
                    PerformLeave(metrics, target_shard, count, player_id, scene_id, session,
                                 sequence, scene_instance, kcp_addr);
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
        PerformAction(metrics_, shard_, player_id, scene_id, msg.payload(), session, msg.sequence());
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
                [metrics = metrics_, target_shard, player_id, scene_id, payload = msg.payload(), session,
                 sequence = msg.sequence()]() {
                    PerformAction(metrics, target_shard, player_id, scene_id, payload, session, sequence);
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
