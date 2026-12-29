#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <unordered_map>
#include <cstddef>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <concurrentqueue.h>
#include <condition_variable>
#include <unordered_set>
#include <future>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <utility>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <climits>
#include <iostream>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <array>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <vector>
#include <cstdint>

import gb.server.scene.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/scene_shard_test.cpp — scene 分片状态纯逻辑单测
//
// 覆盖：运行期线程归属判断（OwnsWorker）、进入/切换/离开、同场景多玩家遍历
//       （广播）、空场景回收、统计计数。
// 片选址公式不在这里测：唯一入口是 SliceWorkerTable::Pick（见
// slice_worker_table_test.cpp），本文件只测 scene 分片的状态机。
// 不启动网络 / Worker 线程。
// ============================================================================



using gb::scene::SceneShard;

TEST_CASE("scene_shard: 运行期按查表得到的 Worker 下标判断线程归属", "[unit][scene][sharding]")
{
    SceneShard shard0(0, 2);
    SceneShard shard1(1, 2);
    CHECK(shard0.SceneCount() == 0);
    CHECK(shard1.SceneCount() == 0);

    // 运行期走全局映射表查出的 Worker 下标，而不是按 scene_id 隐式取模
    CHECK(shard0.OwnsWorker(1));
    CHECK_FALSE(shard0.OwnsWorker(2));
    CHECK(shard1.OwnsWorker(2));
    CHECK_FALSE(shard1.OwnsWorker(1));
    CHECK_FALSE(shard0.OwnsWorker(0));
    CHECK_FALSE(shard1.OwnsWorker(3));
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
