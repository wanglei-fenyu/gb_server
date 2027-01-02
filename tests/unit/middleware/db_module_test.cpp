#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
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
#include <string>
#include <cstdint>

import gb.server.db.core;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/db_module_test.cpp — db 服务纯逻辑模块单测
//   auth_logic（输入校验）、route_store（花名册值与内存视图）、scene_store（片归属/玩家场景位置）
// ============================================================================



using gb::db::AuthCode;
using gb::db::PlayerRoute;
using gb::db::RouteTable;

namespace
{
uint64_t NowUnixMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}
} // namespace

TEST_CASE("auth_logic 输入校验与现有 security 规则一致", "[unit]")
{
    std::string err;
    CHECK(gb::db::ValidateUsername("alice_01", err));
    CHECK(gb::db::ValidateUsername("123", err)); // 允许数字开头
    CHECK_FALSE(gb::db::ValidateUsername("ab", err));
    CHECK_FALSE(gb::db::ValidateUsername("a-b", err));
    CHECK_FALSE(gb::db::ValidateUsername("", err));

    CHECK(gb::db::ValidatePassword("abc12345", err));
    CHECK_FALSE(gb::db::ValidatePassword("short", err));
    CHECK(gb::db::ValidatePassword("has space", err)); // 仅控制字符被禁，空格合法
    CHECK_FALSE(gb::db::ValidatePassword("tab\t12345", err));

    CHECK(std::string(gb::db::CodeName(AuthCode::UserExists)) == "username already exists");
    CHECK(std::string(gb::db::CodeName(AuthCode::Ok)) == "ok");
}

TEST_CASE("route_store 花名册 JSON 往返", "[unit]")
{
    PlayerRoute r;
    r.player_id     = 987654321;
    r.username      = "alice";
    r.group         = 2;
    r.game_instance = 1;
    r.gate_addr     = "127.0.0.1:11401";
    r.epoch         = 7;
    r.subject       = "game.2.1";

    std::string json;
    REQUIRE(gb::db::EncodeRoute(r, json));
    CHECK(json.find("\"player_id\":987654321") != std::string::npos);
    CHECK(json.find("\"epoch\":7") != std::string::npos);

    PlayerRoute out;
    REQUIRE(gb::db::DecodeRoute(json, out));
    CHECK(out.player_id == r.player_id);
    CHECK(out.username == r.username);
    CHECK(out.group == r.group);
    CHECK(out.game_instance == r.game_instance);
    CHECK(out.gate_addr == r.gate_addr);
    CHECK(out.epoch == r.epoch);
    CHECK(out.subject == r.subject);

    CHECK_FALSE(gb::db::DecodeRoute("not json", out));
    CHECK_FALSE(gb::db::DecodeRoute("{}", out)); // player_id=0 视为非法
}

TEST_CASE("route_store RouteTable 增删改查与 epoch", "[unit]")
{
    RouteTable table(1);
    PlayerRoute r;
    r.player_id = 1001; r.group = 1; r.game_instance = 1; r.epoch = 1;
    std::string err;

    REQUIRE(table.Set(r, err));
    CHECK(table.Size() == 1);
    REQUIRE(table.Get(1001).has_value());
    CHECK(table.Get(1001)->epoch == 1);
    CHECK_FALSE(table.Get(9999).has_value());
    const uint64_t e1 = table.NextEpoch(1001);
    CHECK(e1 > 1); // (毫秒时间戳 << 8 | 实例号) 起步（不再从 1 重新数）
    CHECK((e1 & gb::db::kEpochInstanceMask) == 1);
    CHECK(table.NextEpoch(1001) > e1);
    CHECK(table.NextEpoch(9999) > 0);

    SECTION("拒绝旧 epoch")
    {
        PlayerRoute old = r; old.epoch = 0;
        CHECK_FALSE(table.Set(old, err));
        CHECK(err.find("epoch") != std::string::npos);
    }
    SECTION("新 epoch 覆盖同一玩家")
    {
        PlayerRoute newer = r; newer.epoch = 2; newer.gate_addr = "new";
        REQUIRE(table.Set(newer, err));
        CHECK(table.Size() == 1);
        CHECK(table.Get(1001)->gate_addr == "new");
    }
    SECTION("非法字段")
    {
        PlayerRoute bad; bad.player_id = 0;
        CHECK_FALSE(table.Set(bad, err));
        PlayerRoute bad2; bad2.player_id = 1; bad2.group = -1;
        CHECK_FALSE(table.Set(bad2, err));
    }
    SECTION("删除幂等")
    {
        CHECK(table.Del(1001));
        CHECK_FALSE(table.Del(1001));
        CHECK(table.Size() == 0);
    }
    SECTION("epoch 条件删除：旧会话延迟下线不误删新路由")
    {
        CHECK_FALSE(table.Del(1001, 99)); // epoch 不一致拒绝删除
        REQUIRE(table.Get(1001).has_value());
        CHECK(table.Del(1001, 1)); // 一致才删
        CHECK_FALSE(table.Get(1001).has_value());
        CHECK_FALSE(table.Del(1001, 1)); // 已不存在，幂等
    }
    SECTION("重新签发的 epoch 严格递增，不因删除/重复调用回落")
    {
        const uint64_t old_epoch = table.Get(1001)->epoch;
        CHECK(table.Del(1001, old_epoch));
        const uint64_t next = table.NextEpoch(1001);
        CHECK(next > old_epoch); // 删除后重新登录拿到的新 epoch 仍大于旧会话
        CHECK(table.NextEpoch(1001) > next);
    }
    SECTION("Clear 后签发仍严格递增，不依赖每玩家残留状态")
    {
        const uint64_t before = table.NextEpoch(1001);
        table.Clear();
        CHECK(table.Size() == 0);
        CHECK(table.NextEpoch(1001) > before);
    }
}

TEST_CASE("route_store NextEpoch 编码 db 实例号并跨实例唯一", "[unit]")
{
    using gb::db::kEpochInstanceBits;
    using gb::db::kEpochInstanceMask;

    const uint64_t now_before = NowUnixMs();
    RouteTable     db1(1);
    RouteTable     db2(2);
    CHECK(db1.InstanceId() == 1);
    CHECK(db2.InstanceId() == 2);

    // 同一时间量级下，不同 db 实例签发的 epoch 低 8 位不同 => 不会相同
    const uint64_t e1 = db1.NextEpoch(1001);
    const uint64_t e2 = db2.NextEpoch(1001);
    CHECK((e1 & kEpochInstanceMask) == 1);
    CHECK((e2 & kEpochInstanceMask) == 2);
    CHECK(e2 > e1);
    CHECK(e1 != e2);
    CHECK((e1 >> kEpochInstanceBits) >= now_before);
    CHECK((e2 >> kEpochInstanceBits) >= now_before);

    // 同进程内严格递增（共享递增计数），且低 8 位始终是本实例号
    const uint64_t e3 = db2.NextEpoch(2002);
    const uint64_t e4 = db1.NextEpoch(2002);
    CHECK(e3 > e2);
    CHECK(e4 > e3);
    CHECK((e3 & kEpochInstanceMask) == 2);
    CHECK((e4 & kEpochInstanceMask) == 1);

    RouteTable db100(100);
    CHECK(db100.InstanceId() == 100);
    const uint64_t e100 = db100.NextEpoch(3003);
    CHECK((e100 & kEpochInstanceMask) == 100);
    CHECK(e100 > e4);
}

TEST_CASE("route_store NextEpoch 不低于现存路由与 min_epoch", "[unit]")
{
    using gb::db::kEpochInstanceBits;
    using gb::db::kEpochInstanceMask;

    RouteTable  table(3);
    std::string err;
    const uint64_t now = NowUnixMs();

    SECTION("本地现存路由 epoch 高于当前时间：仍严格大于它")
    {
        PlayerRoute r;
        r.player_id = 3001; r.group = 1; r.game_instance = 1;
        r.epoch = ((now + 60000) << kEpochInstanceBits) | 99;
        REQUIRE(table.Set(r, err));
        const uint64_t next = table.NextEpoch(r.player_id);
        CHECK(next > r.epoch);
        CHECK((next & kEpochInstanceMask) == 3);
        // 只抬高毫秒基数，低 8 位仍为本实例号
        CHECK((next >> kEpochInstanceBits) > (r.epoch >> kEpochInstanceBits));
    }
    SECTION("本地表为空时用 min_epoch 兜底（跨 owner/重启，Redis 现存路由）")
    {
        const uint64_t redis_epoch = ((now + 120000) << kEpochInstanceBits) | 88;
        const uint64_t next = table.NextEpoch(4001, redis_epoch);
        CHECK(next > redis_epoch);
        CHECK((next & kEpochInstanceMask) == 3);
        CHECK((next >> kEpochInstanceBits) > (redis_epoch >> kEpochInstanceBits));
    }
    SECTION("min_epoch 低于当前时间时不压低候选值")
    {
        const uint64_t old_epoch = ((now - 60000) << kEpochInstanceBits) | 50;
        const uint64_t next = table.NextEpoch(5001, old_epoch);
        CHECK(next > old_epoch);
        CHECK((next >> kEpochInstanceBits) >= now);
    }
}

TEST_CASE("route_store 会话校验需当前路由正 epoch", "[unit]")
{
    uint64_t    epoch = 0;
    PlayerRoute route;
    route.player_id = 1001;
    route.group = 1;
    route.game_instance = 1;
    route.epoch     = (1700000000000ULL << gb::db::kEpochInstanceBits) | 7;

    // 校验通过 + 路由存在且有正 epoch => 0 并带出权威 epoch
    CHECK(gb::db::ResolveSessionEpoch(0, route, 1001, epoch) == 0);
    CHECK(epoch == route.epoch);

    // 新布局 epoch 经 Redis JSON 往返保持精确（供 Lua/cjson 数值比较）
    std::string json;
    REQUIRE(gb::db::EncodeRoute(route, json));
    PlayerRoute decoded;
    REQUIRE(gb::db::DecodeRoute(json, decoded));
    CHECK(decoded.epoch == route.epoch);

    // 路由缺失（AsyncGet 未找到）=> 1，不能返回 epoch=0 放行
    epoch = 42;
    CHECK(gb::db::ResolveSessionEpoch(-3, PlayerRoute{}, 1001, epoch) == 1);
    CHECK(epoch == 0);

    // 路由读取失败（Redis/解码错误）=> 2
    CHECK(gb::db::ResolveSessionEpoch(-2, route, 1001, epoch) == 2);
    CHECK(epoch == 0);
    CHECK(gb::db::ResolveSessionEpoch(-4, route, 1001, epoch) == 2);

    // 路由 epoch 为 0 或归属不一致 => 1
    PlayerRoute no_epoch = route;
    no_epoch.epoch = 0;
    CHECK(gb::db::ResolveSessionEpoch(0, no_epoch, 1001, epoch) == 1);
    CHECK(epoch == 0);
    CHECK(gb::db::ResolveSessionEpoch(0, route, 2002, epoch) == 1);
    CHECK(epoch == 0);
}

TEST_CASE("route_store 键构造与选项", "[unit]")
{
    gb::db::RouteOptions opts;
    opts.key_prefix = "win_dev:player_route:";
    opts.ttl_sec    = 3600;
    gb::db::RouteStore store(nullptr, opts);
    CHECK(store.Key(1001) == "win_dev:player_route:1001");
    CHECK(store.Options().ttl_sec == 3600);
}

TEST_CASE("scene_store 玩家场景位置 JSON 往返", "[unit]")
{
    gb::db::PlayerScene s;
    s.player_id      = 131063991488349184ull;
    s.slice_id       = 9001;
    s.scene_instance = 2;
    s.kcp_addr       = "192.168.31.124:12301";

    std::string json;
    REQUIRE(gb::db::EncodePlayerScene(s, json));
    CHECK(json.find("\"slice_id\":9001") != std::string::npos);
    CHECK(json.find("\"scene_instance\":2") != std::string::npos);

    gb::db::PlayerScene out;
    REQUIRE(gb::db::DecodePlayerScene(json, out));
    CHECK(out.player_id == s.player_id);
    CHECK(out.slice_id == s.slice_id);
    CHECK(out.scene_instance == s.scene_instance);
    CHECK(out.kcp_addr == s.kcp_addr);

    CHECK_FALSE(gb::db::DecodePlayerScene("not json", out));
    CHECK_FALSE(gb::db::DecodePlayerScene("{}", out));
    // 任一必填字段缺失/非法即视为坏值
    CHECK_FALSE(gb::db::DecodePlayerScene(
        R"({"player_id":1,"slice_id":0,"scene_instance":1,"kcp_addr":"a:1"})", out));
    CHECK_FALSE(gb::db::DecodePlayerScene(
        R"({"player_id":1,"slice_id":7,"scene_instance":0,"kcp_addr":"a:1"})", out));
    CHECK_FALSE(gb::db::DecodePlayerScene(
        R"({"player_id":1,"slice_id":7,"scene_instance":1,"kcp_addr":""})", out));
}

TEST_CASE("scene_store 键构造与选项", "[unit]")
{
    gb::db::SceneStoreOptions opts;
    opts.ttl_sec         = 604800;
    opts.slice_hash_key  = "win_dev:slices";
    opts.presence_prefix = "win_dev:player_scene:";
    gb::db::SceneStore store(nullptr, opts);
    CHECK(store.SceneKey(1001) == "win_dev:player_scene:1001");
    CHECK(store.Options().slice_hash_key == "win_dev:slices");
    CHECK(store.Options().ttl_sec == 604800);
}
