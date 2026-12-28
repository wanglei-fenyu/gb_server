// ============================================================================
// tests/unit/server/scene_shard_test.cpp — scene 分片状态纯逻辑单测
//
// 覆盖：场景 Owner 计算（scene_id % N，Worker 下标 +1）、进入/切换/离开、
//       同场景多玩家遍历（广播）、空场景回收、统计计数。
// 不启动网络 / Worker 线程。
// ============================================================================
#include "common/test_common.h"

#include "scene_shard.h"

#include <algorithm>
#include <vector>

using gb::scene::SceneShard;

TEST_CASE("scene_shard: 场景 Owner 按 scene_id % N 计算且 Worker 下标从 1 开始",
          "[unit][scene][sharding]")
{
    CHECK(SceneShard::OwnerShardOf(100, 2) == 0);
    CHECK(SceneShard::OwnerShardOf(101, 2) == 1);
    CHECK(SceneShard::OwnerWorkerOf(100, 2) == 1);
    CHECK(SceneShard::OwnerWorkerOf(101, 2) == 2);
    CHECK(SceneShard::OwnerShardOf(7, 0) == 0);
    CHECK(SceneShard::OwnerWorkerOf(7, 0) == 0);

    for (uint64_t scene = 1; scene <= 64; ++scene)
    {
        const size_t shard = SceneShard::OwnerShardOf(scene, 4);
        CHECK(shard < 4);
        CHECK(SceneShard::OwnerWorkerOf(scene, 4) == shard + 1);
    }
}

TEST_CASE("scene_shard: 归属判断一进程多 Worker 各管自己的场景", "[unit][scene][sharding]")
{
    SceneShard shard0(0, 2);
    SceneShard shard1(1, 2);
    CHECK(shard0.OwnsScene(100));
    CHECK_FALSE(shard0.OwnsScene(101));
    CHECK(shard1.OwnsScene(101));
    CHECK_FALSE(shard1.OwnsScene(100));
    CHECK(shard0.SceneCount() == 0);
    CHECK(shard1.SceneCount() == 0);
}

TEST_CASE("scene_shard: 同场景多玩家进入、遍历、切换与离开", "[unit][scene]")
{
    SceneShard shard0(0, 2);

    // 两个玩家进入同一张图（scene_id=100 → shard 0）
    const uint64_t prev1 = shard0.Enter(1001, 100, nullptr, 1000);
    const uint64_t prev2 = shard0.Enter(1002, 100, nullptr, 1100);
    CHECK(prev1 == 0);
    CHECK(prev2 == 0);
    CHECK(shard0.HasPlayer(1001));
    CHECK(shard0.HasPlayer(1002));
    CHECK(shard0.InScene(1001, 100));
    CHECK(shard0.SceneOf(1001) == 100);
    CHECK(shard0.SceneOf(1002) == 100);
    CHECK(shard0.SceneCount() == 1);
    CHECK(shard0.PlayerCount() == 2);

    auto* scene = shard0.FindScene(100);
    REQUIRE(scene != nullptr);
    CHECK(scene->scene_id == 100);
    CHECK(scene->players.size() == 2);

    // 场景内广播：同场景所有玩家都能遍历到
    std::vector<uint64_t> targets;
    shard0.ForEachPlayerInScene(100, [&](uint64_t player_id, const gb::SessionPtr&) {
        targets.push_back(player_id);
    });
    std::sort(targets.begin(), targets.end());
    const std::vector<uint64_t> expected_targets{1001, 1002};
    CHECK(targets == expected_targets);

    // 不存在的场景遍历为空
    int visited = 0;
    shard0.ForEachPlayerInScene(999, [&](uint64_t, const gb::SessionPtr&) { ++visited; });
    CHECK(visited == 0);

    // 同片内切换场景：自动从旧场景移出，旧空场景回收
    const uint64_t old = shard0.Enter(1001, 102, nullptr, 2000);
    CHECK(old == 100);
    CHECK(shard0.SceneOf(1001) == 102);
    CHECK(shard0.InScene(1001, 102));
    CHECK_FALSE(shard0.InScene(1001, 100));
    REQUIRE(shard0.FindScene(100) != nullptr);
    CHECK(shard0.FindScene(100)->players.size() == 1); // 1002 还在
    CHECK(shard0.FindScene(102) != nullptr);
    CHECK(shard0.SceneCount() == 2);

    // 离开：返回旧场景、清空归属；空场景回收
    uint64_t left = 0;
    CHECK(shard0.Leave(1002, &left));
    CHECK(left == 100);
    CHECK_FALSE(shard0.HasPlayer(1002));
    CHECK(shard0.SceneOf(1002) == 0);
    CHECK(shard0.DestroySceneIfEmpty(100)); // 100 已无人
    CHECK(shard0.FindScene(100) == nullptr);
    CHECK(shard0.SceneCount() == 1);

    // 非空场景不回收
    CHECK_FALSE(shard0.DestroySceneIfEmpty(102));

    // 离开不在场景的玩家
    CHECK_FALSE(shard0.Leave(9999));
    CHECK_FALSE(shard0.HasPlayer(9999));
    CHECK(shard0.SetSession(9999, nullptr) == false);
    CHECK(shard0.SetSession(1001, nullptr) == true);

    // 重复进入同一场景幂等：返回旧场景，不重复计时/计数
    const uint64_t same = shard0.Enter(1001, 102, nullptr, 3000);
    CHECK(same == 102);
    CHECK(shard0.FindScene(102)->players.size() == 1);

    shard0.Clear();
    CHECK(shard0.SceneCount() == 0);
    CHECK(shard0.PlayerCount() == 0);
    CHECK_FALSE(shard0.HasPlayer(1001));
}

TEST_CASE("scene_shard: EvictPlayer 断线强制移出并回收空场景", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    shard0.Enter(2001, 100, nullptr, 1000);
    shard0.Enter(2002, 100, nullptr, 1000);

    // 不在场景：返回 false
    CHECK_FALSE(shard0.EvictPlayer(9999));
    CHECK_FALSE(shard0.HasPlayer(9999));

    // 还在场景：移出玩家、场景保留（2002 仍在）
    uint64_t removed = 0;
    CHECK(shard0.EvictPlayer(2001, &removed));
    CHECK(removed == 100);
    CHECK_FALSE(shard0.HasPlayer(2001));
    CHECK(shard0.SceneOf(2001) == 0);
    REQUIRE(shard0.FindScene(100) != nullptr);
    CHECK(shard0.FindScene(100)->players.size() == 1);

    // 最后一名玩家断线：移出并回收空场景
    removed = 0;
    CHECK(shard0.EvictPlayer(2002, &removed));
    CHECK(removed == 100);
    CHECK(shard0.FindScene(100) == nullptr);
    CHECK(shard0.SceneCount() == 0);
    CHECK(shard0.PlayerCount() == 0);

    // 重复移出幂等失败
    CHECK_FALSE(shard0.EvictPlayer(2002));
}
