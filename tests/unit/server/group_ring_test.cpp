#include <asio.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <utility>
#include <asio/error.hpp>
#include <set>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <climits>
#include <iostream>
#include <string.h>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <spdlog/spdlog.h>
#include <source_location>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <async_simple/Future.h>
#include <concurrentqueue.h>
#include <queue>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cmath>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <condition_variable>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

import gb.middleware.etcd;
import gb.server.db.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/group_ring_test.cpp — db 从在线 game 实时聚合组权重并重建选组环单测
// ============================================================================



using gb::ServiceDirectory;
using gb::ServiceInstance;
using gb::db::DynamicGroupRing;
using gb::db::GroupWeightsFromGames;

namespace
{

ServiceInstance MakeInst(const std::string& service, int instance, int group, int weight)
{
    ServiceInstance inst;
    inst.service  = service;
    inst.app_type = service == "game" ? 2 : 4;
    inst.instance = instance;
    inst.group    = group;
    inst.weight   = weight;
    inst.tcp_addr = "10.0.0.1:1";
    return inst;
}

std::string JsonOf(const ServiceInstance& inst)
{
    std::string out;
    REQUIRE(gb::EncodeServiceInstance(inst, out));
    return out;
}

} // namespace

TEST_CASE("group_ring 从在线 game 聚合组权重", "[unit]")
{
    const std::vector<ServiceInstance> games{
        MakeInst("game", 1, 1, 2),
        MakeInst("game", 2, 1, 3), // 同组叠加：组 1 = 5
        MakeInst("game", 3, 2, 4),
        MakeInst("game", 4, 3, 0), // 缺失/0 权重按 1
        MakeInst("game", 5, -1, 7),  // 未分组（脏数据）忽略
        MakeInst("game", 0, 1, 9),   // 非法实例号忽略
        MakeInst("gateway", 1, 1, 5), // 非 game 忽略（gateway 的 weight 不动组权重）
    };
    const auto weights = GroupWeightsFromGames(games);
    const std::map<int, int> expected{{1, 5}, {2, 4}, {3, 1}};
    CHECK(weights == expected);
    const std::vector<ServiceInstance> no_games;
    CHECK(GroupWeightsFromGames(no_games).empty());
}

TEST_CASE("group_ring 在线 game 变化时重建/清空选组环", "[unit]")
{
    auto picker = std::make_shared<gb::PlayerPicker>();
    auto dir    = std::make_shared<ServiceDirectory>(gb::ServiceKeyPrefix("win_dev"));
    DynamicGroupRing ring(picker, dir, 64);
    std::string err;

    // 无在线 game：环为空，PickGroup 返回 -1
    REQUIRE(ring.Sync(&err));
    CHECK(ring.Weights().empty());
    CHECK(picker->PickGroup(1) == -1);

    // 加入组 1 一台权重 1 的 game
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 1), JsonOf(MakeInst("game", 1, 1, 1)));
    REQUIRE(ring.Sync(&err));
    {
        const std::map<int, int> expected{{1, 1}};
        CHECK(ring.Weights() == expected);
    }
    CHECK(picker->RingSize() == 64);
    CHECK(picker->PickGroup(12345) == 1);

    // 组 1 再加一台权重 2 的 game：组内权重叠加为 3（环 192 节点）
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 2), JsonOf(MakeInst("game", 2, 1, 2)));
    REQUIRE(ring.Sync(&err));
    {
        const std::map<int, int> expected{{1, 3}};
        CHECK(ring.Weights() == expected);
    }
    CHECK(picker->RingSize() == 192);

    // 新开组 3（权重 2，无需改配置/重启）：环立即含两个组
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 3), JsonOf(MakeInst("game", 3, 3, 2)));
    REQUIRE(ring.Sync(&err));
    {
        const std::map<int, int> expected{{1, 3}, {3, 2}};
        CHECK(ring.Weights() == expected);
    }
    CHECK(picker->RingSize() == 320);
    bool seen1 = false, seen3 = false;
    for (uint64_t id = 1; id <= 200; ++id)
    {
        const int g = picker->PickGroup(id);
        CHECK((g == 1 || g == 3));
        if (g == 1) seen1 = true;
        if (g == 3) seen3 = true;
    }
    CHECK(seen1);
    CHECK(seen3);

    // 组权重表未变化时 Sync 不重建环（Ring 地址/内容不变且不报错）
    const auto ring_before = picker->Ring();
    REQUIRE(ring.Sync(&err));
    CHECK(picker->Ring() == ring_before);

    // 组 1 的 game 全部下线 → 只剩组 3
    dir->ApplyDelete(gb::ServiceKey("win_dev", "game", 1));
    dir->ApplyDelete(gb::ServiceKey("win_dev", "game", 2));
    REQUIRE(ring.Sync(&err));
    {
        const std::map<int, int> expected{{3, 2}};
        CHECK(ring.Weights() == expected);
    }
    CHECK(picker->PickGroup(12345) == 3);

    // 全部下线 → 清空环
    dir->ApplyDelete(gb::ServiceKey("win_dev", "game", 3));
    REQUIRE(ring.Sync(&err));
    CHECK(ring.Weights().empty());
    CHECK(picker->RingSize() == 0);
    CHECK(picker->PickGroup(12345) == -1);
}

TEST_CASE("group_ring 未初始化参数防护", "[unit]")
{
    DynamicGroupRing ring(nullptr, nullptr, 64);
    std::string err;
    CHECK_FALSE(ring.Sync(&err));
    CHECK(err.find("not initialized") != std::string::npos);

    // virtual_nodes 非法时 Sync 报错且不崩溃
    auto picker = std::make_shared<gb::PlayerPicker>();
    auto dir    = std::make_shared<ServiceDirectory>(gb::ServiceKeyPrefix("win_dev"));
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 1), JsonOf(MakeInst("game", 1, 1, 1)));
    DynamicGroupRing bad(picker, dir, 0);
    CHECK_FALSE(bad.Sync(&err));
    CHECK(err.find("virtual_nodes") != std::string::npos);
}
