#include "gb_base_prelude.h"
import gb.runtime.app;
import gb.runtime.worker;

#pragma once
#include "scene_shard.h"

#include <memory>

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
