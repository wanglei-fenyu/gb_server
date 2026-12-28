#pragma once
// ============================================================================
// server/scene_server/scene_handlers.h — scene 消息适配层
//
// 路由规则：
//   - 玩家进入/切换场景（SceneClientMessage.op = enter）时玩家可能尚未绑定，
//     Router(Stateful) 对未绑定的 scene_client_msg 按 uid hash 兜底到某个 Worker；
//     处理器按消息体 scene_id 算出场景 Owner Worker（scene_id % N），
//     不是自己的就转到 Owner Worker 执行。
//   - Owner Worker 把玩家加入本地场景后，向主线程提交
//       SubmitBindSingle(player_id, owner_worker, on_applied)
//     绑定生效（快照发布）后再回 enter ack，避免 ack 先于绑定导致后续消息被丢。
//   - 之后该玩家的所有消息都由实体路由表直接打到场景 Owner Worker；
//     场景内动作只在本 Worker 内广播给同场景玩家，无锁、无跨进程。
//   - 离开场景时提交 SubmitUnbind，生效后回 ack。
//   - gate 检测到玩家断线后通过 NATS 组广播（gb.scene.<group>.broadcast.player.offline；
//     scene 未分组时订阅通配 gb.scene.*.broadcast.player.offline）发来 PlayerOfflineNotify：
//     分片订阅按 player_id 投到某个 Worker，再按实体路由表转发到玩家绑定的场景 Owner
//     Worker；只有实际托管该玩家的分片会移出玩家并解绑，不在任何场景的分片直接忽略。
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "network/io/message_meta.h"
#include "network/io/session.h"
#include "scene_shard.h"
#include "observability/metric_scene.h"
#include "worker/sharding.h"

class SceneClientMessage;

namespace gb::scene
{

class SceneHandlers
{
public:
    SceneHandlers(std::shared_ptr<SceneShard> shard,
                  const gb::ShardSet<SceneShard>* shards,
                  size_t shard_index,
                  size_t shard_count,
                  int group = 0);

    /// 在所属逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

private:
    void OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                         const SceneClientMessage& msg);
    void OnEnter(const gb::Meta& meta, const gb::SessionPtr& session,
                 const SceneClientMessage& msg);
    void OnLeave(const gb::Meta& meta, const gb::SessionPtr& session,
                 const SceneClientMessage& msg);
    void OnAction(const gb::Meta& meta, const gb::SessionPtr& session,
                  const SceneClientMessage& msg);
    void OnPlayerOffline(const gb::Meta& meta, const std::vector<uint8_t>& data);

    std::shared_ptr<SceneShard>    shard_;
    const gb::ShardSet<SceneShard>* shards_{nullptr};
    size_t                         shard_index_{0};
    size_t                         shard_count_{1};
    int                            group_{0};
    gb::metrics::SceneMetrics      metrics_;
};

} // namespace gb::scene
