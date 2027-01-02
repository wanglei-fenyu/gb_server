#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <string_view>
#include <vector>
#include <utility>
#include <set>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <coroutine>
#include <optional>
#include <cassert>
#include <thread>
#include <shared_mutex>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <limits>
#include <async_simple/Executor.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <climits>
#include <iostream>
#include <string.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <asio/ssl.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <deque>
#include <math.h>
#include <list>
#include <system_error>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <ikcp.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <string>
#include <cstdint>
#include <cstddef>

import gb.base.misc;
import gb.contracts;
import gb.runtime.network;
import gb.runtime.router;
import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/worker/sharding_test.cpp — 多逻辑 Worker 框架能力单测
//   ShardIndexOf/ShardWorkerIndex/ShardSet、Router::ResolveWorkerIndex、
//   NetworkManager 按 Worker 槽位查找（未注册回退槽位 0）
// ============================================================================



using gb::ShardIndexOf;
using gb::ShardSet;
using gb::ShardWorkerIndex;

namespace
{

std::shared_ptr<gb::Worker> MakeTestWorker(size_t index)
{
    auto w = std::make_shared<gb::Worker>(gb::Worker::WorkerType::NORMAL);
    w->Init(static_cast<uint32_t>(index), index);
    return w;
}

struct ShardItem
{
    size_t shard{0};
    size_t count{0};
    int    value{0};
};

} // namespace

TEST_CASE("sharding: key 经混合哈希稳定落片且 Worker 下标从 1 开始", "[unit][sharding]")
{
    CHECK(ShardIndexOf(0, 0) == 0);
    CHECK(ShardWorkerIndex(0, 0) == 0);

    CHECK(ShardIndexOf(123, 4) == 3);
    CHECK(ShardIndexOf(123, 1) == 0);
    CHECK(ShardWorkerIndex(7, 4) == 4);
    CHECK(ShardWorkerIndex(8, 4) == 3);

    // 同一 key 多次计算结果一致；所有 key 都落在 [0, count) / [1, count] 范围内
    for (uint64_t key = 0; key < 1024; ++key)
    {
        const size_t shard = ShardIndexOf(key, 4);
        CHECK(shard == ShardIndexOf(key, 4));
        CHECK(shard < 4);
        CHECK(ShardWorkerIndex(key, 4) == shard + 1);
        CHECK(ShardWorkerIndex(key, 4) >= 1);
        CHECK(ShardWorkerIndex(key, 4) <= 4);
    }
}

TEST_CASE("sharding: 低 10 位为 0 的 Snowflake ID 仍均匀落片", "[unit][sharding]")
{
    // 注册间隔通常大于 1ms，Snowflake 序列位恒为 0：player_id 是 1024 的倍数。
    // 直接取模会把所有玩家压到 worker 1；混合哈希后各 Worker 都应分到流量。
    constexpr uint64_t kBasePlayerId = 132651755036083200ULL;
    for (size_t count : {size_t{2}, size_t{3}, size_t{4}, size_t{8}})
    {
        std::vector<size_t> histogram(count, 0);
        for (uint64_t i = 0; i < 2048; ++i)
        {
            const uint64_t playerId = kBasePlayerId + i * 1024ULL;
            ++histogram[ShardIndexOf(playerId, count)];
        }
        for (size_t shard = 0; shard < count; ++shard)
        {
            CHECK(histogram[shard] > 0);
            // 2048 个 key 均分到 2..8 个桶，单桶不应超过 3/4（不退化到单桶）。
            CHECK(histogram[shard] < 2048 * 3 / 4);
        }
    }
}

TEST_CASE("sharding: ShardSet 每片独立对象与按下标/Worker 访问", "[unit][sharding]")
{
    ShardSet<ShardItem> set;
    REQUIRE(set.Empty());

    set.Build(4, [](size_t shard, size_t count) {
        return std::make_shared<ShardItem>(ShardItem{shard, count, 100 + static_cast<int>(shard)});
    });
    REQUIRE(set.Size() == 4);
    CHECK_FALSE(set.Empty());

    for (size_t i = 0; i < 4; ++i)
    {
        auto item = set.At(i);
        REQUIRE(item != nullptr);
        CHECK(item->shard == i);
        CHECK(item->count == 4);
        CHECK(item->value == 100 + static_cast<int>(i));
        if (i > 0)
            CHECK(item != set.At(i - 1)); // 每片一个独立对象
    }
    CHECK(set.At(4) == nullptr);

    // Worker 下标 0 = 主线程（无分片），1..N 对应分片 0..N-1
    CHECK(set.AtWorkerIndex(0) == nullptr);
    CHECK(set.AtWorkerIndex(1) == set.At(0));
    CHECK(set.AtWorkerIndex(4) == set.At(3));
    CHECK(set.AtWorkerIndex(5) == nullptr);

    size_t visited = 0;
    int    sum     = 0;
    set.ForEach([&](const std::shared_ptr<ShardItem>& item) {
        ++visited;
        sum += item->value;
    });
    CHECK(visited == 4);
    CHECK(sum == 100 + 101 + 102 + 103);

    // 空工厂构造出空片：遍历跳过空片
    set.Build(2, nullptr);
    CHECK(set.Size() == 2);
    CHECK(set.At(0) == nullptr);
    visited = 0;
    set.ForEach([&](const std::shared_ptr<ShardItem>&) { ++visited; });
    CHECK(visited == 0);

    set.Clear();
    CHECK(set.Empty());
}

TEST_CASE("router: ResolveWorkerIndex Stateful 按实体绑定解析", "[unit][router][sharding]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);

    // 系统消息（uid==0）固定主线程
    CHECK(router.ResolveWorkerIndex(0, 0) == 0);
    // 未绑定实体 → 丢弃
    CHECK(router.ResolveWorkerIndex(0, 12345) == gb::Router::kInvalidWorkerIndex);

    router.BindEntity(100, 200, 3);
    router.FreezeEntityRoutes();
    CHECK(router.ResolveWorkerIndex(0, 100) == 3);
    CHECK(router.ResolveWorkerIndex(0, 199) == 3);
    CHECK(router.ResolveWorkerIndex(0, 200) == gb::Router::kInvalidWorkerIndex);
    CHECK(router.ResolveWorkerIndex(0, 99) == gb::Router::kInvalidWorkerIndex);
}

TEST_CASE("router: ResolveWorkerIndex Stateless 与 hash 选 Worker 一致", "[unit][router][sharding]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateless);

    auto w1 = MakeTestWorker(1);
    auto w2 = MakeTestWorker(2);
    auto w3 = MakeTestWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();

    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 0) == 0);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 7) == 1);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 8) == 2);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 9) == 2);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 10) == 2);
    // 同一 key 重复解析结果稳定
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 7) == router.ResolveWorkerIndex(gb::MT_Login, 7));
    // 与 ShardWorkerIndex 同一混合哈希规则
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 123456) ==
          ShardWorkerIndex(123456, 3));
}

TEST_CASE("network_manager: 处理器按目标 Worker 槽位查找并回退槽位 0",
          "[unit][network][sharding]")
{
    auto* net = gb::NetworkManager::Instance();
    constexpr uint32_t kMainType  = 0x7E000001u;
    constexpr uint32_t kOtherType = 0x7E000002u;
    const std::string  kMethod    = "unit.sharding.rpc";

    gb::net_listen_fun listen_fn =
        [](const gb::SessionPtr&, const gb::ReadBufferPtr&, gb::Meta&, int, int64_t) {};
    gb::rpc_listen_fun rpc_fn =
        [](const gb::SessionPtr&, const gb::ReadBufferPtr&, gb::Meta&, int, int64_t) {};

    // 主线程槽位（当前线程无归属 Worker → 槽位 0）
    net->ListenOption(kMainType, listen_fn, "test");
    net->RegisterOption(kMethod, rpc_fn);

    // 槽位 0 注册的处理器对任意目标 Worker 都可查（先查目标槽位，未注册回退槽位 0）
    CHECK(static_cast<bool>(net->FindListenFunction(kMainType)));
    CHECK(static_cast<bool>(net->FindListenFunction(0, kMainType)));
    CHECK(static_cast<bool>(net->FindListenFunction(1, kMainType)));
    CHECK(static_cast<bool>(net->FindListenFunction(64, kMainType)));
    // 越界 Worker 下标按槽位 0 处理
    CHECK(static_cast<bool>(net->FindListenFunction(999, kMainType)));
    CHECK(static_cast<bool>(net->FindRpcFunction(gb::md5::MD5Hash64(kMethod.c_str()))));
    CHECK(static_cast<bool>(net->FindRpcFunction(3, gb::md5::MD5Hash64(kMethod.c_str()))));
    // 未注册的类型/方法返回空
    CHECK_FALSE(static_cast<bool>(net->FindListenFunction(2, kOtherType)));
    CHECK_FALSE(static_cast<bool>(net->FindRpcFunction(2, gb::md5::MD5Hash64("no.such.method"))));

    net->UnListen(kMainType, "test");
    net->UnRegister(kMethod);
    CHECK_FALSE(static_cast<bool>(net->FindListenFunction(kMainType)));
    CHECK_FALSE(static_cast<bool>(net->FindListenFunction(2, kMainType)));
    CHECK_FALSE(static_cast<bool>(net->FindRpcFunction(gb::md5::MD5Hash64(kMethod.c_str()))));
}

TEST_CASE("router: 运行期 SubmitBindSingle/Unbind 在冻结后生效并回调", "[unit][router][sharding]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);
    auto w1 = MakeTestWorker(1);
    auto w2 = MakeTestWorker(2);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.Freeze();

    int  callbacks        = 0;
    bool visible_in_cb    = false;
    router.SubmitBindSingle(42, 2, [&]() {
        ++callbacks;
        // 回调执行时快照已发布，查路由一定命中新绑定
        visible_in_cb = (router.ResolveWorkerIndex(0, 42) == 2);
    });

    // 提交后未冻结：不生效、不回调
    CHECK(callbacks == 0);
    CHECK(router.ResolveWorkerIndex(0, 42) == gb::Router::kInvalidWorkerIndex);

    router.FreezeEntityRoutes();
    CHECK(callbacks == 1);
    CHECK(visible_in_cb);
    CHECK(router.ResolveWorkerIndex(0, 42) == 2);

    // 解绑同样在冻结后才生效
    int unbind_cb = 0;
    router.SubmitUnbind(42, [&]() {
        ++unbind_cb;
        CHECK(router.ResolveWorkerIndex(0, 42) == gb::Router::kInvalidWorkerIndex);
    });
    CHECK(router.ResolveWorkerIndex(0, 42) == 2);
    CHECK(unbind_cb == 0);
    router.FreezeEntityRoutes();
    CHECK(unbind_cb == 1);
    CHECK(router.ResolveWorkerIndex(0, 42) == gb::Router::kInvalidWorkerIndex);
}

TEST_CASE("router: Stateful 未绑定仅允许兜底类型按 hash 落片", "[unit][router][sharding]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);
    router.AllowUnboundTypes({static_cast<uint32_t>(gb::MT_Scene_ClientMsg)});

    auto w1 = MakeTestWorker(1);
    auto w2 = MakeTestWorker(2);
    auto w3 = MakeTestWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();

    // 未绑定的场景消息按 uid hash 兜底
    CHECK(router.ResolveWorkerIndex(gb::MT_Scene_ClientMsg, 7) == 1);
    // 未绑定的普通消息仍丢弃
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 7) == gb::Router::kInvalidWorkerIndex);
    // 兜底解析与 ShardWorkerIndex 一致
    CHECK(router.ResolveWorkerIndex(gb::MT_Scene_ClientMsg, 12345) ==
          ShardWorkerIndex(12345, 3));

    // 绑定后命中实体表（即使 hash 指向别的 Worker）
    router.SubmitBindSingle(7, 3);
    router.FreezeEntityRoutes();
    CHECK(router.ResolveWorkerIndex(gb::MT_Scene_ClientMsg, 7) == 3);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 7) == 3);

    // 解绑后回到兜底规则
    router.SubmitUnbind(7);
    router.FreezeEntityRoutes();
    CHECK(router.ResolveWorkerIndex(gb::MT_Scene_ClientMsg, 7) == 1);
    CHECK(router.ResolveWorkerIndex(gb::MT_Login, 7) == gb::Router::kInvalidWorkerIndex);
}

TEST_CASE("router: SubmitUnbindIf 仅解绑仍归预期 Worker 的实体", "[unit][router][sharding]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);
    auto w1 = MakeTestWorker(1);
    auto w2 = MakeTestWorker(2);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.Freeze();

    router.SubmitBindSingle(51, 2);
    router.SubmitBindSingle(52, 1);
    router.FreezeEntityRoutes();
    CHECK(router.LookupEntityWorker(51) == 2);
    CHECK(router.LookupEntityWorker(52) == 1);
    CHECK(router.LookupEntityWorker(99) == gb::LockFreeRouteTable::kInvalidWorker);

    int applied = 0;
    int skipped = 0;
    // 期望的 Worker 不匹配：不解绑，只走 on_skipped
    router.SubmitUnbindIf(51, 1, [&]() { ++applied; }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 0);
    CHECK(skipped == 1);
    CHECK(router.LookupEntityWorker(51) == 2);

    // 匹配时解绑，只走 on_applied（回调时快照已发布）
    router.SubmitUnbindIf(51, 2, [&]() {
        ++applied;
        CHECK(router.LookupEntityWorker(51) == gb::LockFreeRouteTable::kInvalidWorker);
    }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 1);
    CHECK(skipped == 1);
    CHECK(router.LookupEntityWorker(51) == gb::LockFreeRouteTable::kInvalidWorker);

    // 不在路由表：不解绑，走 on_skipped
    router.SubmitUnbindIf(77, 1, [&]() { ++applied; }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 1);
    CHECK(skipped == 2);

    // 同一批：Bind 52 到新 Worker 2 后，针对旧 Worker 1 的 UnbindIf 被跳过，针对新 Worker 2 的才解绑
    router.SubmitBindSingle(52, 2);
    router.SubmitUnbindIf(52, 1, [&]() { ++applied; }, [&]() { ++skipped; });
    router.SubmitUnbindIf(52, 2, [&]() { ++applied; }, [&]() { ++skipped; });
    router.FreezeEntityRoutes();
    CHECK(applied == 2);
    CHECK(skipped == 3);
    CHECK(router.LookupEntityWorker(52) == gb::LockFreeRouteTable::kInvalidWorker);
}
