// ============================================================================
// gb.server.scene.app — 头文件合并模块（S8）
// 源：server/scene_server/scene_handlers.h, server/scene_server/SceneWorkerLogic.h, server/scene_server/SceneApp.h
// ============================================================================
module;
#include <utility>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
class SceneClientMessage;

export module gb.server.scene.app;
export import gb.base.metrics;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.scene.core;
export {
// ============================================================================
// server/scene_server/scene_handlers.h — scene 消息适配层
//
// 路由规则（客户端 KCP 直连 scene，gate 与 scene 之间只有 NATS 离线广播）：
//   - 客户端直连后第一次进入场景片会携带 slice_id；此时玩家尚未绑定，
//     Router(Stateful) 通过 AllowUnboundTypes 让 scene_client_msg 按 uid hash
//     兜底落到任意 Worker；处理器用 SliceWorkerTable 查「片 ID → Worker」全局映射表
//     （首次由 SliceWorkerTable::Pick 确定性登记，之后一律查表），不是自己的就转到
//     Owner Worker 执行。
//   - Owner Worker 把玩家加入本地片（搬家）后，向主线程提交
//       SubmitBindSingle(player_id, owner_worker, on_applied)
//     注册到实体路由表；绑定生效（快照发布）后再回 enter ack，避免 ack 先于绑定
//     导致后续消息被丢。
//   - 之后该玩家的所有消息都由 Router 的实体路由表直接打到片的 Owner Worker；
//     片内动作只在本 Worker 内广播给同片玩家，无锁、无跨进程。
//   - 离开场景 / 玩家离线时提交 SubmitUnbind，删除实体路由表项后回 ack / 结束。
//   - gate 检测到玩家断线后通过 NATS 组广播（gb.scene.<group>.broadcast.player.offline；
//     scene 未分组时订阅通配 gb.scene.*.broadcast.player.offline）发来 PlayerOfflineNotify：
//     分片订阅按 player_id 投到某个 Worker，再按实体路由表转发到玩家绑定的场景 Owner
//     Worker；只有实际托管该玩家的分片会移出玩家并解绑，不在任何场景的分片直接忽略。
//   - 跨实例切图走 NATS 定向通道 gb.scene.switch.<实例号>（不带队列组）：
//     发布方点名哪台 scene 实例就只有哪台收到，帧格式复用 SceneClientMessage，
//     op=enter 迁入指定片 / op=leave 移出当前片并解绑，回包统一 SceneReply。
//     一次跨实例切图 = 给旧实例发 leave + 给新实例发 enter 两条定向消息。
//   - 玩家场景位置：进入/切图成功后经 db（gb.db.req scene.presence.bind）覆盖写
//     player_scene:<player_id>；离开/离线发 scene.presence.unbind（按 scene_instance +
//     slice_id 条件删，旧场景延迟到达的清理不会误删新位置）。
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

// ============================================================================
// server/scene_server/SceneWorkerLogic.h — scene 的逻辑 Worker（生命周期编排）
//
// 每个 shard 对应一个 Worker，持有自己那片的 SceneShard 与 SceneHandlers；
// 场景片由 SliceWorkerTable 全局映射表绑定到 Worker，同片玩家通过实体路由表绑到该 Worker。
// ============================================================================


class SceneWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 分片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::scene::SceneShard>* shards{nullptr};
        size_t                                     shard_index{0};
        size_t                                     shard_count{1};
        int                                        group{0};
        /// 本实例号与 KCP 直连地址：随 player_scene 写进 Redis，供 scene.get 查询
        int                                        instance{0};
        std::string                                kcp_addr;
    };

    explicit SceneWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                                        deps_;
    std::shared_ptr<gb::scene::SceneShard>      shard_;
    std::shared_ptr<gb::scene::SceneHandlers>   handlers_;
    std::string                                 worker_label_;
    gb::metrics::SceneMetrics                   metrics_;
};

class SceneApp : public ServerApp
{
public:
    SceneApp(int argc, char* argv[]);
    ~SceneApp() override = default;

protected:
    /// 在 ServerApp 创建/注册 Worker 之前把 Router 切到 Stateful，
    /// 并允许首次进入（携带 slice_id、玩家未绑定）的消息按 hash 兜底落片，
    /// 处理器再查 SliceWorkerTable 全局映射表转到片的 Owner Worker。
    int OnInit() override;
    int OnServerInit() override;
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    gb::ShardSet<gb::scene::SceneShard> shards_;
};
} // export
