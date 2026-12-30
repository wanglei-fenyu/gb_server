// ============================================================================
// gb.server.scene.app : application — SceneWorkerLogic 与 SceneApp
// ============================================================================
module;
#include <utility>
#include <memory>
#include <string>
#include <vector>
class SceneClientMessage;

export module gb.server.scene.app : application;
import gb.base.metrics;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.scene.core;
import :handlers;
export {
// ============================================================================
// server/scene/app/application/scene_app-application.cppm — scene 的逻辑 Worker（生命周期编排）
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
        /// 场景直连心跳超时策略（config.yml heartbeat.client，与 gateway 共用一套参数）
        gb::scene::SceneHeartbeatPolicy            heartbeat;
        /// App 持有的「分片下标 → SceneHandlers」表（OnSessionClosed 跨线程投递用），
        /// OnStartup 建好 handlers_ 后登记，线程未启动前由主线程预分配。
        std::vector<std::shared_ptr<gb::scene::SceneHandlers>>* handlers_by_shard{nullptr};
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
    /// 心跳/空闲超时维护节流（OnTick 每帧调用，维护每 1s 跑一次）
    float                                       since_maintain_{0.0f};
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
    /// 直连会话关闭（IO 线程）：按 shards 逐个 Post 到对应 Worker，由负责该会话的
    /// 分片检查是否仍托管该玩家并退出场景片（kcpserver/tcp 都会走这里）。
    void OnSessionClosed(const gb::SessionPtr& session) override;

private:
    gb::ShardSet<gb::scene::SceneShard> shards_;
    /// 分片下标 → 该分片的 SceneHandlers；仅在 Worker 启动阶段写入，运行期只读。
    std::vector<std::shared_ptr<gb::scene::SceneHandlers>> handlers_by_shard_;
};
} // export
