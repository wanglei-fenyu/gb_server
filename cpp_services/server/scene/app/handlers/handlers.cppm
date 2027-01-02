// ============================================================================
// gb.server.scene.app : handlers — SceneHandlers 场景消息处理器
// ============================================================================
module;
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
class SceneClientMessage;

export module gb.server.scene.app : handlers;
import gb.base.metrics;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.scene.core;
export {
// ============================================================================
// server/scene/app/handlers/handlers.cppm — scene 消息适配层
//
// 路由规则（客户端 KCP 直连 scene，gate 与 scene 之间只有 NATS 离线广播）：
//   - 客户端直连后第一次进入场景片会携带 slice_id；此时玩家尚未绑定，
//     Router(Stateful) 通过 AllowUnboundTypes 让 scene_client_msg 按 uid hash
//     兜底落到任意 Worker；处理器用 SliceWorkerTable 查「片 ID → Worker」全局映射表
//     （首次由 SliceWorkerTable::Pick 确定性登记，之后一律查表），不是自己的就转到
//     Owner Worker 执行。
//   - 登录代次（epoch）由 db 的 SessionVerifyResp 下发：首包 token 校验通过后写入
//     SceneAuthCache，enter 把它记到 ScenePlayer；离线通知只有 epoch 完全一致才退片，
//     心跳/动作等后续消息在 switch-enter（epoch 未知）时用首包认证的 epoch 补全。
//     每次校验尝试有独立 generation，关闭/重试后的迟到回调不能提交或分发消息。
//   - 每次 enter/switch-enter 先在 SceneEnterTable 登记代次与目标 Owner Worker；
//     目标 Worker 只在票据仍是最新代次时才写入分片并提交实体路由绑定，
//     旧分片的残留副本由新 Owner 按代次清理，避免同一玩家同时挂在两个分片。
//   - Owner Worker 把玩家加入本地片（搬家）后，向主线程提交
//       SubmitBindSingle(player_id, owner_worker, on_applied)
//     注册到实体路由表；绑定生效（快照发布）后再回 enter ack，避免 ack 先于绑定
//     导致后续消息被丢。
//   - 之后该玩家的所有消息都由 Router 的实体路由表直接打到片的 Owner Worker；
//     片内动作只在本 Worker 内广播给同片玩家，无锁、无跨进程。
//   - 离开场景 / 玩家离线时提交 SubmitUnbindIf(player_id, 本 Worker)，仅当实体路由
//     仍归本 Worker 时才删除，避免旧分片的离开/超时解绑新 Owner 的路由；随后回 ack / 结束。
//     同时销毁该玩家的 KCP 直连会话：离开（含跨实例切图离开旧实例）在回包发出后
//     异步关闭；玩家离线（gate 的离线通知）在退片时关闭。KCP 是 UDP，没有握手/关闭
//     包语义，不主动关会话会一直占着连接数（gb_connections_current）和会话对象。
//   - 反向清理：直连会话关闭（网络异常 / 服务端主动关 / 客户端断开）时，
//     SceneApp::OnSessionClosed 投递到各分片 Worker，按会话反查玩家并走离线路径退片解绑。
//   - gate 检测到玩家断线后通过 NATS 组广播（scene.<group>.broadcast.player.offline；
//     scene 未分组时订阅通配 scene.*.broadcast.player.offline）发来 PlayerOfflineNotify：
//     分片订阅按 player_id 投到某个 Worker，再按实体路由表转发到玩家绑定的场景 Owner
//     Worker；只有实际托管该玩家且通知 epoch 与 ScenePlayer 登录 epoch 完全一致的分片
//     才会移出玩家并解绑，不在场景或 epoch 不匹配的直接忽略。
//   - 跨实例切图走 NATS 定向通道 scene.switch.<实例号>（不带队列组）：
//     发布方点名哪台 scene 实例就只有哪台收到，帧格式复用 SceneClientMessage，
//     op=enter 迁入指定片 / op=leave 移出当前片并解绑，回包统一 SceneReply。
//     一次跨实例切图 = 给旧实例发 leave + 给新实例发 enter 两条定向消息。
//     定向 enter 没有客户端 token，epoch 记 0（未知）并沿用本进程已记录的 epoch；
//     客户端首包认证后（enter/ping/action）再补上权威 epoch，之前离线通知不按 epoch 驱逐。
//   - 玩家场景位置：进入/切图成功后经 db（db.req scene.presence.bind）覆盖写
//     <cluster>:player_scene:<player_id>；离开/离线发 scene.presence.unbind（按 scene_instance +
//     slice_id 条件删，旧场景延迟到达的清理不会误删新位置）。
//   - 场景直连心跳：客户端在 KCP 连接上发 MT_Heartbeat_Ping，scene 回 MT_Heartbeat_Pong
//     并刷新该玩家活跃；SceneHandlers::Maintain（Worker 每秒）按 heartbeat.client 参数判定
//     心跳漏报 / idle 超时，超时玩家按离线路径退片、解绑实体路由、删除场景位置并关闭会话，
//     保证 UDP 半开连接（gateway 仍在线但 scene 通道已断）也能回收连接数。
// ============================================================================



namespace gb::scene
{

class SceneHandlers
{
public:
    SceneHandlers(std::shared_ptr<SceneShard> shard,
                  const gb::ShardSet<SceneShard>* shards,
                  size_t shard_index,
                  size_t shard_count,
                  int group = 0,
                  int scene_instance = 0,
                  std::string kcp_addr = {});

    /// 在所属逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

    /// 直连会话关闭回调（由 SceneApp::OnSessionClosed 投递到本 Worker 线程）：
    /// 若该会话仍托管着场景内玩家，则移出场景片并解绑实体路由/场景位置。
    void OnSceneSessionClosed(const gb::SessionPtr& session);

    /// 周期维护（在所属 Worker 的 OnTick 上调用）：心跳漏报 / idle 超时退片、
    /// 解绑实体路由、发布场景位置删除并关闭直连会话。
    void Maintain(int64_t now_ms, const SceneHeartbeatPolicy& policy);

private:
    /// 场景心跳 ping：回 pong 并刷新活跃（只对仍在场景内的玩家生效）。
    void OnPing(const gb::Meta& meta, const gb::SessionPtr& session,
                const gb::ReadBufferPtr& buffer);
    void OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                         const SceneClientMessage& msg);
    /// token 认证通过后按 op 分发（enter/leave/action）。
    void DispatchClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                               const SceneClientMessage& msg, uint64_t epoch);
    void OnEnter(const gb::Meta& meta, const gb::SessionPtr& session,
                 const SceneClientMessage& msg, uint64_t epoch);
    void OnLeave(const gb::Meta& meta, const gb::SessionPtr& session,
                 const SceneClientMessage& msg, uint64_t epoch);
    void OnAction(const gb::Meta& meta, const gb::SessionPtr& session,
                  const SceneClientMessage& msg, uint64_t epoch);
    void OnPlayerOffline(const gb::Meta& meta, const std::vector<uint8_t>& data);
    void OnSceneSwitch(const gb::Meta& meta, const std::vector<uint8_t>& data,
                       const std::string& reply_to);

    std::shared_ptr<SceneShard>    shard_;
    const gb::ShardSet<SceneShard>* shards_{nullptr};
    size_t                         shard_index_{0};
    size_t                         shard_count_{1};
    int                            group_{0};
    /// 本实例号与 KCP 直连地址：进/切场景成功后随 player_scene 写入 db（scene.get 查得到）
    int                            scene_instance_{0};
    std::string                    kcp_addr_;
    gb::metrics::SceneMetrics      metrics_;
};

} // namespace gb::scene
} // export
