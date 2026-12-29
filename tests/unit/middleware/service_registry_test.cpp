#include <asio.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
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
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <climits>
#include <map>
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
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>

import gb.middleware.etcd;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/service_registry_test.cpp — etcd 键、结构化注册值与发现缓存单测
// ============================================================================



using gb::ServiceInstance;

TEST_CASE("service_registry 键构造", "[unit]")
{
    CHECK(gb::ServiceKeyPrefix("win_dev") == "/win_dev/services/");
    CHECK(gb::GroupKeyPrefix("win_dev") == "/win_dev/groups/");
    CHECK(gb::ServiceKey("win_dev", "game", 2) == "/win_dev/services/game/2");
    CHECK(gb::GroupKey("win_dev", 1, "game", 2) == "/win_dev/groups/1/game/2");
    CHECK(gb::GroupKey("win_dev", 3, "gateway", 1) == "/win_dev/groups/3/gateway/1");
}

TEST_CASE("service_registry 按组发现前缀", "[unit]")
{
    CHECK(gb::GroupServicePrefix("win_dev", 1, "game") == "/win_dev/groups/1/game/");
    CHECK(gb::GroupServicePrefix("win_dev", 12, "gateway") == "/win_dev/groups/12/gateway/");
    CHECK(gb::ServicePrefix("win_dev", "game") == "/win_dev/services/game/");
    CHECK(gb::ServicePrefix("win_dev", "gateway") == "/win_dev/services/gateway/");
}

TEST_CASE("service_registry 注册值 JSON 往返", "[unit]")
{
    ServiceInstance in;
    in.service   = "game";
    in.app_type  = 2;
    in.instance  = 3;
    in.group     = 1;
    in.tcp_addr  = "127.0.0.1:11200";
    in.admin_addr = "127.0.0.1:30200";
    in.load      = 42;
    in.capacity  = 1000;
    in.weight    = 2;

    std::string json;
    REQUIRE(gb::EncodeServiceInstance(in, json));
    CHECK(json.find("\"service\":\"game\"") != std::string::npos);
    CHECK(json.find("\"app_type\":2") != std::string::npos);
    CHECK(json.find("\"group\":1") != std::string::npos);
    CHECK(json.find("\"weight\":2") != std::string::npos);

    ServiceInstance out;
    REQUIRE(gb::DecodeServiceInstance(json, out));
    CHECK(out.service == in.service);
    CHECK(out.app_type == in.app_type);
    CHECK(out.instance == in.instance);
    CHECK(out.group == in.group);
    CHECK(out.tcp_addr == in.tcp_addr);
    CHECK(out.admin_addr == in.admin_addr);
    CHECK(out.load == in.load);
    CHECK(out.capacity == in.capacity);
    CHECK(out.weight == in.weight);
}

TEST_CASE("service_registry 注册键集合", "[unit]")
{
    ServiceInstance grouped;
    grouped.service = "game"; grouped.instance = 2; grouped.group = 1;
    const std::vector<std::string> expected_grouped{"/win_dev/services/game/2", "/win_dev/groups/1/game/2"};
    CHECK(gb::RegistrationKeys("win_dev", grouped) == expected_grouped);

    grouped.group = -1; // 未分组：只写主键，不产生 /win_dev/groups/-1/... 脏键
    const std::vector<std::string> expected_ungrouped{"/win_dev/services/game/2"};
    CHECK(gb::RegistrationKeys("win_dev", grouped) == expected_ungrouped);
}

TEST_CASE("service_registry 可解码 Go 侧注册值", "[unit]")
{
    // Go etcdclient.EncodeServiceInstance 的实际输出（字段顺序/空值均不省略）。
    const std::string go_json =
        R"({"service":"login","app_type":5,"instance":1,"group":-1,"tcp_addr":"","http_addr":"192.168.31.124:18500","admin_addr":"192.168.31.124:18500","load":0,"capacity":0,"weight":0})";
    ServiceInstance out;
    REQUIRE(gb::DecodeServiceInstance(go_json, out));
    CHECK(out.service == "login");
    CHECK(out.app_type == 5);
    CHECK(out.instance == 1);
    CHECK(out.group == -1);
    CHECK(out.http_addr == "192.168.31.124:18500");
    CHECK(out.admin_addr == "192.168.31.124:18500");
    CHECK(out.tcp_addr.empty());
    CHECK(out.load == 0);

    // 反向：C++ 编码出的值应含同样的 10 个字段，Go 侧单测会校验精确字符串。
    std::string cpp_json;
    REQUIRE(gb::EncodeServiceInstance(out, cpp_json));
    for (const char* field : {"\"service\"", "\"app_type\"", "\"instance\"", "\"group\"",
                             "\"tcp_addr\"", "\"http_addr\"", "\"admin_addr\"",
                             "\"load\"", "\"capacity\"", "\"weight\""})
        CHECK(cpp_json.find(field) != std::string::npos);
}

TEST_CASE("service_registry 解码拒绝非法值", "[unit]")
{
    ServiceInstance out;
    CHECK_FALSE(gb::DecodeServiceInstance("not json", out));
    CHECK_FALSE(gb::DecodeServiceInstance("{}", out)); // 缺 service/app_type/instance
    CHECK_FALSE(gb::DecodeServiceInstance(R"({"service":"game","app_type":0,"instance":1})", out));
}

TEST_CASE("service_registry 发现缓存", "[unit]")
{
    gb::RegistryCache cache;
    ServiceInstance g1;
    g1.service = "game"; g1.app_type = 2; g1.instance = 1; g1.group = 1; g1.load = 10;
    ServiceInstance g2;
    g2.service = "game"; g2.app_type = 2; g2.instance = 2; g2.group = 2; g2.load = 20;
    ServiceInstance gw;
    gw.service = "gateway"; gw.app_type = 4; gw.instance = 1; gw.group = 1;

    std::string v1, v2, vgw;
    REQUIRE(gb::EncodeServiceInstance(g1, v1));
    REQUIRE(gb::EncodeServiceInstance(g2, v2));
    REQUIRE(gb::EncodeServiceInstance(gw, vgw));

    cache.ApplyPut(gb::ServiceKey("win_dev", "game", 1), v1);
    cache.ApplyPut(gb::ServiceKey("win_dev", "game", 2), v2);
    cache.ApplyPut(gb::ServiceKey("win_dev", "gateway", 1), vgw);
    CHECK(cache.Size() == 3);
    CHECK(cache.All().size() == 3);

    auto games = cache.HealthyGames(1);
    REQUIRE(games.size() == 1);
    CHECK(games[0].instance == 1);
    CHECK(games[0].load == 10);
    CHECK(cache.HealthyGames(2).size() == 1);
    CHECK(cache.HealthyGames(99).empty());

    auto gws = cache.HealthyGateways(1);
    REQUIRE(gws.size() == 1);
    CHECK(gws[0].service == "gateway");

    SECTION("重复 put 覆盖不重复")
    {
        ServiceInstance updated = g1;
        updated.load = 77;
        std::string vu;
        REQUIRE(gb::EncodeServiceInstance(updated, vu));
        cache.ApplyPut(gb::ServiceKey("win_dev", "game", 1), vu);
        CHECK(cache.Size() == 3);
        CHECK(cache.HealthyGames(1)[0].load == 77);
    }
    SECTION("非法值等同删除")
    {
        cache.ApplyPut(gb::ServiceKey("win_dev", "game", 1), "broken");
        CHECK(cache.Size() == 2);
        CHECK(cache.HealthyGames(1).empty());
    }
    SECTION("delete 与 clear")
    {
        cache.ApplyDelete(gb::ServiceKey("win_dev", "game", 1));
        CHECK(cache.Size() == 2);
        cache.Clear();
        CHECK(cache.Size() == 0);
    }
}
