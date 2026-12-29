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
#include <vector>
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
#include <cstdint>
#include <map>
#include <memory>
#include <string>

import gb.middleware.etcd;
import gb.server.db.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/gateway_directory_test.cpp — db 侧在线 gateway 目录单测
//
// 覆盖：DynamicGroupRing 从在线 game 的 -w 聚合组权重 → PlayerPicker 定组 →
//       从 etcd 快照挑同组在线 gateway；地址上下线即时反映；IsOnline 判断。
// 纯内存快照，不启动网络 / etcd。
// ============================================================================



using gb::PlayerPicker;
using gb::ServiceDirectory;
using gb::ServiceInstance;
using gb::db::DynamicGroupRing;
using gb::db::EtcdGatewayDirectory;

namespace
{

std::string GatewayJson(int instance, int group, const std::string& tcp_addr)
{
    ServiceInstance inst;
    inst.service  = "gateway";
    inst.app_type = 4;
    inst.instance = instance;
    inst.group    = group;
    inst.tcp_addr = tcp_addr;
    std::string out;
    REQUIRE(gb::EncodeServiceInstance(inst, out));
    return out;
}

std::string GameJson(int instance, int group, int weight)
{
    ServiceInstance inst;
    inst.service  = "game";
    inst.app_type = 2;
    inst.instance = instance;
    inst.group    = group;
    inst.weight   = weight;
    inst.tcp_addr = "10.0.0.9:11200";
    std::string out;
    REQUIRE(gb::EncodeServiceInstance(inst, out));
    return out;
}

uint64_t FindPlayerInGroup(const PlayerPicker& picker, int group)
{
    for (uint64_t id = 1; id < 100000; ++id)
    {
        if (picker.PickGroup(id) == group)
            return id;
    }
    FAIL("找不到属于目标组的测试玩家");
    return 0;
}

} // namespace

TEST_CASE("db gateway_directory 按玩家组选在线 gateway", "[unit]")
{
    auto picker = std::make_shared<PlayerPicker>();
    auto dir    = std::make_shared<ServiceDirectory>(gb::ServiceKeyPrefix("win_dev"));
    // 在线 game 决定有哪些组：组 1、组 2 各有一台 game（权重组 2 用 2 验证生效）
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 1), GameJson(1, 1, 1));
    dir->ApplyPut(gb::ServiceKey("win_dev", "game", 2), GameJson(2, 2, 2));

    auto ring = std::make_shared<DynamicGroupRing>(picker, dir, 64);
    std::string err;
    REQUIRE(ring->Sync(&err));
    {
        const std::map<int, int> expected{{1, 1}, {2, 2}};
        CHECK(ring->Weights() == expected);
    }
    REQUIRE(picker->RingSize() == 192);

    dir->ApplyPut(gb::ServiceKey("win_dev", "gateway", 1), GatewayJson(1, 1, "10.0.0.1:11400"));
    dir->ApplyPut(gb::ServiceKey("win_dev", "gateway", 2), GatewayJson(2, 1, "10.0.0.2:11401"));
    dir->ApplyPut(gb::ServiceKey("win_dev", "gateway", 3), GatewayJson(3, 2, "10.0.0.3:11402"));

    EtcdGatewayDirectory gw(dir, ring);

    const uint64_t p1 = FindPlayerInGroup(*picker, 1);
    const uint64_t p2 = FindPlayerInGroup(*picker, 2);

    // 组 1 只会在组 1 的两台在线 gate 里挑；同一玩家确定性选中同一个地址
    const std::string a1 = gw.PickForPlayer(p1);
    CHECK((a1 == "10.0.0.1:11400" || a1 == "10.0.0.2:11401"));
    CHECK(gw.PickForPlayer(p1) == a1);
    CHECK(gw.IsOnline(a1));

    // 组 2 只能选组 2 的 gate，不会跨组
    CHECK(gw.PickForPlayer(p2) == "10.0.0.3:11402");
    CHECK(gw.IsOnline("10.0.0.3:11402"));
    CHECK_FALSE(gw.IsOnline("10.0.0.99:11400"));
    CHECK_FALSE(gw.IsOnline(""));

    // 组 2 的 gate 下线（租约过期 / DELETE 事件）→ 该组玩家立即拿不到地址
    dir->ApplyDelete(gb::ServiceKey("win_dev", "gateway", 3));
    CHECK(gw.PickForPlayer(p2).empty());
    CHECK_FALSE(gw.IsOnline("10.0.0.3:11402"));
    CHECK_FALSE(gw.PickForPlayer(p1).empty());

    // 重启后以新地址上线 → 立即生效
    dir->ApplyPut(gb::ServiceKey("win_dev", "gateway", 3), GatewayJson(3, 2, "10.0.0.33:11402"));
    CHECK(gw.PickForPlayer(p2) == "10.0.0.33:11402");
    CHECK(gw.IsOnline("10.0.0.33:11402"));
    CHECK_FALSE(gw.IsOnline("10.0.0.3:11402"));

    // 组 2 的 game 全部下线 → 选组环自动移除组 2，原组 2 玩家被重新分到仍在线的组 1，
    // 于是拿到组 1 的在线 gate（不再选已无 game 的组 2 的 gate）
    dir->ApplyDelete(gb::ServiceKey("win_dev", "game", 2));
    const std::string after = gw.PickForPlayer(p2);
    CHECK((after == "10.0.0.1:11400" || after == "10.0.0.2:11401"));
}
