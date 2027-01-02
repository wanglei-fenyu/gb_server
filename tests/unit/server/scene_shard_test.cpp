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

import gb.net.base;
import gb.runtime.router;
import gb.server.scene.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/scene_shard_test.cpp — scene 分片状态纯逻辑单测
//
// 覆盖：运行期线程归属判断（OwnsWorker）、进入/切换/离开、同场景多玩家遍历
//       （广播）、空场景回收、统计计数；登录 epoch 记录与离线 epoch 精确匹配、
//       switch-enter 首包认证补全 epoch、过期副本按进入代次清理；
//       SceneAuthCache 过期/关闭回调栅栏、SceneEnterTable 进入代次仲裁、
//       结合 Router 的进入/离开所有权切换与条件解绑。
// 片选址公式不在这里测：唯一入口是 SliceWorkerTable::Pick（见
// slice_worker_table_test.cpp），本文件只测 scene 分片的状态机。
// 不启动网络 / Worker 线程。
// ============================================================================



using gb::scene::SceneShard;

namespace
{
/// 单测用轻量会话句柄：只构造 asio 对象，不启动 IO、不连接。
gb::SessionPtr MakeSceneSession()
{
    static gb::IoService ios;
    static gb::Endpoint  ep;
    return std::make_shared<gb::Session>(gb::NET_TYPE::NT_SERVER, ios, ep);
}

/// SceneEnterTable 是进程级单例：每个用例开始/结束都清空，避免用例间串状态。
struct EnterTableReset
{
    EnterTableReset() { gb::scene::SceneEnterTable::Instance().Clear(); }
    ~EnterTableReset() { gb::scene::SceneEnterTable::Instance().Clear(); }
};
} // namespace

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
    const uint64_t prev1 = shard0.Enter(1001, 100, nullptr, 1000, 61);
    const uint64_t prev2 = shard0.Enter(1002, 100, nullptr, 1100, 62);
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
    const uint64_t old = shard0.Enter(1001, 102, nullptr, 2000, 61);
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
    const uint64_t same = shard0.Enter(1001, 102, nullptr, 3000, 61);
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
    shard0.Enter(2001, 100, nullptr, 1000, 71);
    shard0.Enter(2002, 100, nullptr, 1000, 72);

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

TEST_CASE("scene_shard: 离开/移出返回直连会话，并支持按会话反查玩家", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    auto session_a = MakeSceneSession();
    auto session_b = MakeSceneSession();

    shard0.Enter(3001, 200, session_a, 1000, 81);
    shard0.Enter(3002, 200, session_b, 1000, 82);
    CHECK(shard0.FindPlayerBySession(session_a.get()) == 3001);
    CHECK(shard0.FindPlayerBySession(session_b.get()) == 3002);
    CHECK(shard0.FindPlayerBySession(nullptr) == 0);

    // 刷新会话后反查跟随最新会话
    auto session_a2 = MakeSceneSession();
    CHECK(shard0.SetSession(3001, session_a2));
    CHECK(shard0.FindPlayerBySession(session_a.get()) == 0);
    CHECK(shard0.FindPlayerBySession(session_a2.get()) == 3001);

    // 离开返回旧场景 + 被移除会话，之后反查不到
    uint64_t left_scene = 0;
    gb::SessionPtr removed;
    CHECK(shard0.Leave(3001, &left_scene, &removed));
    CHECK(left_scene == 200);
    CHECK(removed == session_a2);
    CHECK(shard0.FindPlayerBySession(session_a2.get()) == 0);
    CHECK(shard0.SceneCount() == 1); // 3002 仍在

    // 强制移出同样返回会话，并在最后一人离开时回收空场景
    gb::SessionPtr evicted;
    uint64_t removed_scene = 0;
    CHECK(shard0.EvictPlayer(3002, &removed_scene, &evicted));
    CHECK(removed_scene == 200);
    CHECK(evicted == session_b);
    CHECK(shard0.FindPlayerBySession(session_b.get()) == 0);
    CHECK(shard0.SceneCount() == 0);
}

TEST_CASE("scene_shard: 场景心跳活跃刷新、漏报与 idle 超时移出", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    gb::scene::SceneHeartbeatPolicy policy;
    policy.interval_sec     = 10;
    policy.miss             = 3;
    policy.idle_timeout_sec = 45;

    auto session_a = MakeSceneSession();
    auto session_b = MakeSceneSession();
    auto stranger  = MakeSceneSession();
    shard0.Enter(4001, 300, session_a, 1000, 91, 31);
    shard0.Enter(4002, 300, session_b, 1000, 92, 32);

    // 收到消息/心跳刷新活跃；陌生会话不能给当前玩家续命
    CHECK(shard0.TouchPlayer(4001, session_a, 6000));
    CHECK_FALSE(shard0.TouchPlayer(4001, stranger, 6000));
    CHECK_FALSE(shard0.TouchPlayer(9999, session_a, 6000));

    // 4002 距上次活跃超过 1 个 interval 记 1 次漏报，4001 已刷新不记
    CHECK(shard0.TakeHeartbeatMissed(11500, policy).empty());
    CHECK(shard0.HasPlayer(4002));
    CHECK(shard0.TakeHeartbeatMissed(25000, policy).empty()); // 2 个间隔，仍未达阈值 3

    // 满 3 个间隔（30s）无活跃：移出场景并返回玩家/片/会话，其他玩家不受影响
    auto missed = shard0.TakeHeartbeatMissed(31000, policy);
    REQUIRE(missed.size() == 1);
    CHECK(missed[0].player_id == 4002);
    CHECK(missed[0].scene_id == 300);
    CHECK(missed[0].session == session_b);
    CHECK(missed[0].epoch == 92);
    CHECK(missed[0].enter_generation == 32);
    CHECK_FALSE(shard0.HasPlayer(4002));
    CHECK(shard0.HasPlayer(4001));

    // 跨实例切图进入时会话为空，首次心跳补上连接
    auto late_session = MakeSceneSession();
    shard0.Enter(4003, 301, nullptr, 1000, 93, 33);
    CHECK(shard0.TouchPlayer(4003, late_session, 2000));
    CHECK(shard0.FindPlayerBySession(late_session.get()) == 4003);

    // 4001 最近活跃 6000，超过 idle_timeout(45s) 后移出；空场景全部回收
    auto expired = shard0.TakeIdleExpired(51001, policy);
    REQUIRE(expired.size() == 2);
    bool saw_4001 = false;
    bool saw_4003 = false;
    for (const auto& entry : expired)
    {
        if (entry.player_id == 4001)
        {
            saw_4001 = true;
            CHECK(entry.scene_id == 300);
            CHECK(entry.session == session_a);
            CHECK(entry.epoch == 91);
            CHECK(entry.enter_generation == 31);
        }
        if (entry.player_id == 4003)
        {
            saw_4003 = true;
            CHECK(entry.scene_id == 301);
            CHECK(entry.session == late_session);
            CHECK(entry.epoch == 93);
            CHECK(entry.enter_generation == 33);
        }
    }
    CHECK(saw_4001);
    CHECK(saw_4003);
    CHECK(shard0.SceneCount() == 0);
    CHECK(shard0.PlayerCount() == 0);
}

TEST_CASE("scene_shard: 登录 epoch 记录与 switch-enter 首包认证补全", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    auto session_a = MakeSceneSession();

    // 跨实例切图进入：没有 token，epoch 未知(0)；此时离线通知不能按 epoch 驱逐（由心跳/idle 兜底）
    shard0.Enter(5001, 400, nullptr, 1000, 0);
    CHECK(shard0.HasPlayer(5001));
    CHECK(shard0.EpochOf(5001) == 0);
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5001, 0));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5001, 77));

    // 首包认证带来权威 epoch：补到玩家上，之后严格匹配
    CHECK(shard0.MatchesOrAdoptEpoch(5001, 77));
    CHECK(shard0.EpochOf(5001) == 77);
    CHECK(shard0.MatchesOfflineEpoch(5001, 77));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5001, 76));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5001, 0));
    CHECK_FALSE(shard0.MatchesOrAdoptEpoch(5001, 78));
    CHECK(shard0.EpochOf(5001) == 77);

    // 不在场景的玩家不采用 epoch
    CHECK_FALSE(shard0.MatchesOrAdoptEpoch(5999, 1));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5999, 1));

    // 新登录（更高 epoch）重新进入：新认证 epoch 替换旧值，旧 epoch 离线通知不再匹配
    shard0.Enter(5001, 401, session_a, 2000, 88);
    CHECK(shard0.EpochOf(5001) == 88);
    CHECK(shard0.MatchesOfflineEpoch(5001, 88));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5001, 77));
    CHECK_FALSE(shard0.MatchesOrAdoptEpoch(5001, 77));
    CHECK(shard0.EpochOf(5001) == 88);
}

TEST_CASE("scene_shard: 离线通知按 epoch 精确匹配才允许驱逐", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    auto session = MakeSceneSession();
    shard0.Enter(5101, 410, session, 1000, 900, 41);

    // 旧 epoch / epoch==0 的迟到离线通知不能驱逐
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5101, 899));
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5101, 0));
    CHECK(shard0.HasPlayer(5101));

    // 匹配的 epoch 才继续走 EvictPlayer
    REQUIRE(shard0.MatchesOfflineEpoch(5101, 900));
    uint64_t removed_scene = 0;
    gb::SessionPtr removed_session;
    CHECK(shard0.EvictPlayer(5101, &removed_scene, &removed_session));
    CHECK(removed_scene == 410);
    CHECK(removed_session == session);
    CHECK_FALSE(shard0.MatchesOfflineEpoch(5101, 900)); // 已不在场景
}

TEST_CASE("scene_shard: EvictStaleCopy 只按进入代次清理过期副本", "[unit][scene]")
{
    SceneShard shard0(0, 2);
    auto stale_session = MakeSceneSession();
    shard0.Enter(6001, 500, stale_session, 1000, 42, 10);
    shard0.Enter(6002, 500, nullptr, 1000, 42, 10);
    CHECK(shard0.EnterGenerationOf(6001) == 10);

    // 同代次或更小阈值：不算过期副本，不清理
    uint64_t left_scene = 0;
    CHECK_FALSE(shard0.EvictStaleCopy(6001, 10, &left_scene));
    CHECK_FALSE(shard0.EvictStaleCopy(6001, 9, &left_scene));
    CHECK(shard0.HasPlayer(6001));
    CHECK(shard0.EnterGenerationOf(6001) == 10);

    // 新代次接管：旧副本被移除，其他玩家不受影响
    gb::SessionPtr removed_session;
    CHECK(shard0.EvictStaleCopy(6001, 11, &left_scene, &removed_session));
    CHECK(left_scene == 500);
    CHECK(removed_session == stale_session);
    CHECK_FALSE(shard0.HasPlayer(6001));
    CHECK(shard0.EnterGenerationOf(6001) == 0);
    CHECK(shard0.HasPlayer(6002));
    CHECK(shard0.FindScene(500) != nullptr);

    // 更新代次的副本不会被旧代次阈值清掉
    shard0.Enter(6002, 500, nullptr, 2000, 42, 12);
    CHECK_FALSE(shard0.EvictStaleCopy(6002, 11, &left_scene));
    CHECK(shard0.HasPlayer(6002));
    CHECK_FALSE(shard0.EvictStaleCopy(6999, 99, &left_scene));
}

TEST_CASE("scene_auth: 认证回调按 generation/会话关闭栅栏，旧回调不能覆盖新 epoch", "[unit][scene][auth]")
{
    auto& auth = gb::scene::SceneAuthCache::Instance();

    auto session = MakeSceneSession();
    auth.Erase(session.get());
    const uint64_t gen1 = auth.BeginVerify(session, 9001);
    REQUIRE(gen1 != 0);
    // 同一连接在途校验未超时：拒绝重复首包
    CHECK(auth.BeginVerify(session, 9001) == 0);
    // 提交前不能当已认证；token/玩家/会话必须一致
    CHECK_FALSE(auth.IsAuthed(session, 9001, "token-a", true));
    REQUIRE(auth.Commit(session, 9001, "token-a", 101, gen1));
    uint64_t epoch = 0;
    CHECK(auth.IsAuthed(session, 9001, "token-a", true, &epoch));
    CHECK(epoch == 101);
    CHECK_FALSE(auth.IsAuthed(session, 9001, "wrong-token", true));
    CHECK_FALSE(auth.IsAuthed(session, 9002, "token-a", true));
    // 心跳等无 token 消息只校验会话归属
    CHECK(auth.IsAuthed(session, 9001, {}, false, &epoch));

    // 重新校验：旧代次回调不能提交或覆盖新 epoch
    const uint64_t gen2 = auth.BeginVerify(session, 9001);
    REQUIRE(gen2 != 0);
    CHECK(gen2 != gen1);
    CHECK_FALSE(auth.Commit(session, 9001, "token-old", 101, gen1));
    CHECK_FALSE(auth.IsAuthed(session, 9001, "token-a", true)); // pending 期间不认证
    REQUIRE(auth.Commit(session, 9001, "token-b", 202, gen2));
    CHECK(auth.IsAuthed(session, 9001, "token-b", true, &epoch));
    CHECK(epoch == 202);
    CHECK_FALSE(auth.IsAuthed(session, 9001, "token-a", true));

    // Erase 后的迟到 Commit 不得提交，也不得覆盖后续新条目的 epoch
    auto session2 = MakeSceneSession();
    auth.Erase(session2.get());
    const uint64_t gen3 = auth.BeginVerify(session2, 9002);
    REQUIRE(gen3 != 0);
    auth.Erase(session2.get());
    CHECK_FALSE(auth.Commit(session2, 9002, "token-c", 303, gen3));
    CHECK_FALSE(auth.IsAuthed(session2, 9002, "token-c", true));
    const uint64_t gen4 = auth.BeginVerify(session2, 9002);
    REQUIRE(gen4 != 0);
    REQUIRE(auth.Commit(session2, 9002, "token-d", 404, gen4));
    CHECK_FALSE(auth.Commit(session2, 9002, "token-c", 303, gen3));
    CHECK_FALSE(auth.Fail(session2, gen3)); // 旧代次失败回调不得删除新条目
    CHECK(auth.IsAuthed(session2, 9002, "token-d", true, &epoch));
    CHECK(epoch == 404);

    // 会话关闭后：Commit 失败，IsAuthed 拒绝，且不能再发起校验
    auto session3 = MakeSceneSession();
    auth.Erase(session3.get());
    const uint64_t gen5 = auth.BeginVerify(session3, 9003);
    REQUIRE(gen5 != 0);
    session3->ShutDown();
    CHECK_FALSE(auth.Commit(session3, 9003, "token-e", 505, gen5));
    CHECK_FALSE(auth.IsAuthed(session3, 9003, "token-e", true));
    CHECK(auth.BeginVerify(session3, 9003) == 0);

    // 会话关闭后的失败回调同样不算有效回调（条目被清理、返回 false）
    auto session5 = MakeSceneSession();
    auth.Erase(session5.get());
    const uint64_t gen7 = auth.BeginVerify(session5, 9005);
    REQUIRE(gen7 != 0);
    session5->ShutDown();
    CHECK_FALSE(auth.Fail(session5, gen7));
    CHECK_FALSE(auth.IsAuthed(session5, 9005, "token-f", true));

    // 正常失败回调只清理本次代次，之后可重新校验
    auto session4 = MakeSceneSession();
    auth.Erase(session4.get());
    const uint64_t gen6 = auth.BeginVerify(session4, 9004);
    REQUIRE(gen6 != 0);
    CHECK(auth.Fail(session4, gen6));
    CHECK_FALSE(auth.Fail(session4, gen6));
    CHECK(auth.BeginVerify(session4, 9004) != 0);

    auth.Erase(session.get());
    auth.Erase(session2.get());
    auth.Erase(session3.get());
    auth.Erase(session4.get());
    auth.Erase(session5.get());
}

TEST_CASE("scene_enter: 同玩家 enter 代次仲裁、旧 epoch 拒绝与未知 epoch 沿用", "[unit][scene][enter]")
{
    EnterTableReset reset;
    auto& table = gb::scene::SceneEnterTable::Instance();

    const auto t1 = table.Begin(7001, 1, 100);
    REQUIRE(t1.generation != 0);
    CHECK(t1.owner_worker == 1);
    CHECK(t1.epoch == 100);
    CHECK(t1.previous_worker == 0);
    CHECK(table.IsCurrent(t1));
    CHECK(table.CurrentOwner(7001) == 1);
    CHECK(table.CurrentGeneration(7001) == t1.generation);

    // 新代次成为最新：旧票据失效且不能执行进入
    const auto t2 = table.Begin(7001, 2, 100);
    CHECK(t2.generation > t1.generation);
    CHECK(t2.previous_worker == 1);
    CHECK_FALSE(table.IsCurrent(t1));
    CHECK(table.IsCurrent(t2));
    int t1_runs = 0;
    CHECK_FALSE(table.RunIfCurrent(t1, [&]() { ++t1_runs; }));
    CHECK(t1_runs == 0);
    int t2_runs = 0;
    // 注意：RunIfCurrent 持表锁执行 fn，fn 内不能再调用本表方法（避免自锁）。
    CHECK(table.RunIfCurrent(t2, [&]() { ++t2_runs; }));
    CHECK(t2_runs == 1);

    // 旧登录（更低 epoch）的 enter 被拒绝：不产生新代次、不改变最新记录
    const auto stale = table.Begin(7001, 3, 99);
    CHECK(stale.generation == 0);
    CHECK_FALSE(table.IsCurrent(stale));
    CHECK(table.IsCurrent(t2));
    CHECK(table.CurrentOwner(7001) == 2);

    // 新登录（更高 epoch）接管；旧代次 End 不能清掉新记录
    const auto t3 = table.Begin(7001, 3, 101);
    CHECK(t3.generation > t2.generation);
    CHECK(t3.epoch == 101);
    CHECK(t3.previous_worker == 2);
    CHECK_FALSE(table.IsCurrent(t2));
    CHECK_FALSE(table.RunIfCurrent(t2, [&]() {}));
    CHECK_FALSE(table.EndIfCurrent(7001, t2.generation));
    CHECK(table.IsCurrent(t3));
    CHECK(table.EndIfCurrent(7001, t3.generation));
    CHECK(table.CurrentOwner(7001) == 0);
    CHECK_FALSE(table.IsCurrent(t3));
    CHECK_FALSE(table.EndIfCurrent(7001, t3.generation));

    // 跨实例切图 epoch=0：沿用已记录 epoch，不把已知代次覆盖成未知
    const auto k1 = table.Begin(7002, 1, 500);
    REQUIRE(k1.generation != 0);
    const auto k2 = table.Begin(7002, 2, 0);
    CHECK(k2.epoch == 500);
    CHECK(k2.owner_worker == 2);
    CHECK(k2.previous_worker == 1);
    CHECK(table.IsCurrent(k2));
    // 全新玩家的 switch-enter：epoch 保持未知(0)
    const auto k3 = table.Begin(7003, 1, 0);
    CHECK(k3.generation != 0);
    CHECK(k3.epoch == 0);
    CHECK(table.IsCurrent(k3));

    // 非法参数返回无效票据
    CHECK(table.Begin(0, 1, 1).generation == 0);
    CHECK(table.Begin(7004, 0, 1).generation == 0);
    CHECK_FALSE(table.IsCurrent(gb::scene::SceneEnterTable::Ticket{}));
}

TEST_CASE("scene: 并发 enter 只保留一个分片副本，旧分片条件解绑不影响新 Owner", "[unit][scene][router]")
{
    EnterTableReset reset;
    auto& table = gb::scene::SceneEnterTable::Instance();
    SceneShard shard0(0, 3);
    SceneShard shard1(1, 3);
    SceneShard shard2(2, 3);
    std::array<gb::scene::SceneShard*, 4> shards{nullptr, &shard0, &shard1, &shard2};

    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);

    constexpr uint64_t kPlayer = 8001;
    // 模拟 handler 中 PerformEnter 的旧 Owner 清理（EvictPreviousOwnerCopy）。
    auto evict_previous = [&](const gb::scene::SceneEnterTable::Ticket& ticket) {
        if (ticket.previous_worker == 0 || ticket.previous_worker == ticket.owner_worker ||
            ticket.previous_worker >= shards.size())
            return;
        auto* prev = shards[ticket.previous_worker];
        if (!prev)
            return;
        uint64_t left_scene = 0;
        if (prev->EvictStaleCopy(kPlayer, ticket.generation, &left_scene) && left_scene != 0)
            prev->DestroySceneIfEmpty(left_scene);
    };
    // 模拟 PerformEnter：仅当票据仍是最新代次时写分片并提交实体绑定；
    // 旧代次被丢弃时也清理它记录的旧 Owner 上的过期副本。
    auto perform_enter = [&](const gb::scene::SceneEnterTable::Ticket& ticket, uint64_t scene_id) {
        if (ticket.owner_worker == 0 || ticket.owner_worker >= shards.size() ||
            !shards[ticket.owner_worker])
            return false;
        auto* target = shards[ticket.owner_worker];
        if (!table.RunIfCurrent(ticket, [&]() {
                target->Enter(kPlayer, scene_id, nullptr, 1000, ticket.epoch, ticket.generation);
                router.SubmitBindSingle(kPlayer, ticket.owner_worker);
            }))
        {
            evict_previous(ticket);
            return false;
        }
        evict_previous(ticket);
        return true;
    };

    // 首次进入 worker 1
    const auto t1 = table.Begin(kPlayer, 1, 300);
    REQUIRE(t1.generation != 0);
    REQUIRE(perform_enter(t1, 100));
    router.FreezeEntityRoutes();
    CHECK(router.LookupEntityWorker(kPlayer) == 1);
    CHECK(shard0.HasPlayer(kPlayer));
    CHECK(shard0.EpochOf(kPlayer) == 300);
    CHECK(shard0.EnterGenerationOf(kPlayer) == t1.generation);

    // 旧路由冻结前连续到达两个跨 Worker enter：只有最新代次能进入
    const auto t2 = table.Begin(kPlayer, 2, 300);
    const auto t3 = table.Begin(kPlayer, 3, 300);
    CHECK_FALSE(perform_enter(t2, 200)); // 旧代次直接丢弃，不写 shard1
    CHECK_FALSE(shard1.HasPlayer(kPlayer));
    CHECK_FALSE(shard0.HasPlayer(kPlayer)); // t2 记录的旧 Owner（worker 1）副本被清理
    CHECK(perform_enter(t3, 300));
    router.FreezeEntityRoutes();
    CHECK(router.LookupEntityWorker(kPlayer) == 3);
    CHECK(shard2.HasPlayer(kPlayer));
    CHECK(shard2.EnterGenerationOf(kPlayer) == t3.generation);
    CHECK_FALSE(shard0.HasPlayer(kPlayer));
    CHECK_FALSE(shard1.HasPlayer(kPlayer));

    // 旧分片（worker 1/2）的超时/离开条件解绑：不得删除新 Owner(worker 3) 的路由
    int applied = 0;
    int skipped = 0;
    router.SubmitUnbindIf(kPlayer, 1, [&]() { ++applied; }, [&]() { ++skipped; });
    router.SubmitUnbindIf(kPlayer, 2, [&]() { ++applied; }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 0);
    CHECK(skipped == 2);
    CHECK(router.LookupEntityWorker(kPlayer) == 3);
    CHECK(shard2.HasPlayer(kPlayer));

    // 新 Owner 自己离开：条件匹配才解绑
    router.SubmitUnbindIf(kPlayer, 3, [&]() {
        ++applied;
        CHECK(router.LookupEntityWorker(kPlayer) == gb::LockFreeRouteTable::kInvalidWorker);
    }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 1);
    CHECK(skipped == 2);
    CHECK(router.LookupEntityWorker(kPlayer) == gb::LockFreeRouteTable::kInvalidWorker);

    // 离开：结束进入记录并移出分片；之后重新进入 worker 1（新登录 epoch 301）正常接管
    CHECK(table.EndIfCurrent(kPlayer, t3.generation));
    uint64_t left_scene = 0;
    CHECK(shard2.Leave(kPlayer, &left_scene));
    CHECK(left_scene == 300);
    CHECK_FALSE(shard2.HasPlayer(kPlayer));
    const auto t4 = table.Begin(kPlayer, 1, 301);
    REQUIRE(t4.generation != 0);
    CHECK(t4.previous_worker == 0);
    REQUIRE(perform_enter(t4, 400));
    router.FreezeEntityRoutes();
    CHECK(router.LookupEntityWorker(kPlayer) == 1);
    CHECK(shard0.HasPlayer(kPlayer));
    CHECK(shard0.EpochOf(kPlayer) == 301);
    CHECK(shard0.EnterGenerationOf(kPlayer) == t4.generation);
    CHECK_FALSE(shard2.HasPlayer(kPlayer));
}
