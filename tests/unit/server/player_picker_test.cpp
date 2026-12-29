#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <mutex>
#include <utility>
#include <set>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <async_simple/Future.h>
#include <concurrentqueue.h>
#include <queue>
#include <string.h>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cmath>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <climits>
#include <iostream>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <condition_variable>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <spdlog/spdlog.h>
#include <source_location>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <string>
#include <vector>
#include <cstdint>

import gb.server.db.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/player_picker_test.cpp — 首次登录选址（一致性 hash + 组内负载/权重）单测
// ============================================================================



using gb::GameNode;
using gb::PlayerPicker;

namespace
{

using WeightMap = std::map<int, int>;

std::vector<GameNode> TwoGroupNodes()
{
    return {
        GameNode{1, 1, 20, 100, true, "gb.game.1.1"},
        GameNode{1, 2, 5,  100, true, "gb.game.1.2"},
        GameNode{2, 1, 10, 100, true, "gb.game.2.1"},
    };
}

} // namespace

TEST_CASE("player_picker hash 环确定性", "[unit]")
{
    WeightMap weights{{1, 1}, {2, 1}};

    PlayerPicker a, b;
    std::string err;
    REQUIRE(a.Init(weights, 64, err));
    REQUIRE(b.Init(weights, 64, err));
    REQUIRE(a.RingSize() == 128);

    for (uint64_t id : {1ULL, 42ULL, 1001ULL, 99999999ULL})
    {
        CHECK(a.PickGroup(id) == b.PickGroup(id));
        const int g = a.PickGroup(id);
        CHECK((g == 1 || g == 2));
    }
    CHECK(PlayerPicker::Hash("player:1001") == PlayerPicker::Hash("player:1001"));
    CHECK(PlayerPicker::Hash("player:1001") != PlayerPicker::Hash("player:1002"));
}

TEST_CASE("player_picker 权重与扩容迁移", "[unit]")
{
    WeightMap one{{1, 1}};
    WeightMap two{{1, 1}, {2, 2}}; // 组 2 权重 2 → 虚拟节点更多

    PlayerPicker p1, p2;
    std::string err;
    REQUIRE(p1.Init(one, 64, err));
    REQUIRE(p2.Init(two, 64, err));
    CHECK(p1.RingSize() == 64);
    CHECK(p2.RingSize() == 192);

    int moved = 0, stayed = 0, to_new = 0;
    for (uint64_t id = 1; id <= 500; ++id)
    {
        const int before = p1.PickGroup(id);
        const int after  = p2.PickGroup(id);
        if (before == after) ++stayed;
        else { ++moved; if (after == 2) ++to_new; }
    }
    // 一致性 hash：加组只迁移部分玩家，且新组因权重 2 应拿到多数迁移
    CHECK(stayed > 0);
    CHECK(moved > 0);
    CHECK(to_new * 2 >= moved);
}

TEST_CASE("player_picker 组内选最闲且拒绝跨组/不健康/满载", "[unit]")
{
    WeightMap weights{{1, 1}, {2, 1}};
    PlayerPicker p;
    std::string err;
    REQUIRE(p.Init(weights, 64, err));

    // 找到落在组 1 的玩家 ID
    uint64_t id = 1;
    while (p.PickGroup(id) != 1 && id < 10000) ++id;
    REQUIRE(p.PickGroup(id) == 1);

    auto nodes = TwoGroupNodes();
    GameNode out;
    REQUIRE(p.PickGame(id, nodes, out, err));
    CHECK(out.group == 1);
    CHECK(out.instance == 2); // 5/100 < 20/100
    CHECK(out.subject == "gb.game.1.2");

    SECTION("跳过不健康与满载实例")
    {
        nodes[1].healthy = false;
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 1);
        nodes[0].load = 100; // 满载
        CHECK_FALSE(p.PickGame(id, nodes, out, err));
        CHECK(err.find("无可用") != std::string::npos);
    }
    SECTION("比例相同选实例号小的")
    {
        nodes[0].load = 5;
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 1);
    }
    SECTION("机器权重放大有效容量（高配机器分更多玩家）")
    {
        nodes[1].load   = 20; // 与 nodes[0] 相同的负载
        nodes[1].weight = 5;  // 高配：有效容量 100*5=500 → 20/500 < 20/100
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 2);

        nodes[1].load = 500; // 达到 weight 后的有效容量 → 满载跳过
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 1);
    }
    SECTION("只有别的组节点时失败")
    {
        std::vector<GameNode> other{GameNode{2, 1, 0, 100, true, "gb.game.2.1"}};
        CHECK_FALSE(p.PickGame(id, other, out, err));
    }
}

TEST_CASE("player_picker 未初始化、清空与非法参数", "[unit]")
{
    PlayerPicker p;
    CHECK(p.PickGroup(1) == -1);
    GameNode out;
    std::string err;
    CHECK_FALSE(p.PickGame(1, TwoGroupNodes(), out, err));

    WeightMap empty;
    CHECK_FALSE(p.Init(empty, 64, err));
    WeightMap one{{1, 1}};
    CHECK_FALSE(p.Init(one, 0, err));
    REQUIRE(p.Init(one, 64, err));
    CHECK(p.RingSize() == 64);
    p.Clear();
    CHECK(p.PickGroup(1) == -1);
    CHECK(p.RingSize() == 0);
}

TEST_CASE("player_picker 环上限等比压缩", "[unit]")
{
    // 100 个组 * 权重 100 * 64 节点远超 65536 → 压缩到上限内且每组至少 1 个节点
    WeightMap weights;
    for (int g = 1; g <= 100; ++g)
        weights[g] = 100;
    PlayerPicker p;
    std::string err;
    REQUIRE(p.Init(weights, 64, err));
    CHECK(p.RingSize() <= 65536);
    CHECK(p.RingSize() >= 100);
    CHECK(p.PickGroup(1) >= 1);
}
