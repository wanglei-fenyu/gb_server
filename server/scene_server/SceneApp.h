#pragma once
#include "app/server_app.h"
#include "scene_shard.h"
#include "worker/sharding.h"

#include <memory>

class SceneApp : public ServerApp
{
public:
    SceneApp(int argc, char* argv[]);
    ~SceneApp() override = default;

protected:
    /// 在 ServerApp 创建/注册 Worker 之前把 Router 切到 Stateful，
    /// 并允许未绑定的进场景消息按 hash 兜底落片（处理器再按 scene_id 转给场景 Owner）。
    int OnInit() override;
    int OnServerInit() override;
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    gb::ShardSet<gb::scene::SceneShard> shards_;
};
