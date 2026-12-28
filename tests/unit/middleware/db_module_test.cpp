// ============================================================================
// tests/unit/middleware/db_module_test.cpp — db 服务纯逻辑模块单测
//   auth_logic（输入校验 / 玩家 ID 生成）、route_store（花名册值与内存视图）
// ============================================================================
#include "common/test_common.h"

#include "auth_logic.h"
#include "route_store.h"

#include <string>

using gb::db::AuthCode;
using gb::db::PlayerRoute;
using gb::db::RouteTable;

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

TEST_CASE("auth_logic 玩家 ID 稳定且可区分", "[unit]")
{
    const uint64_t a1 = gb::db::MakePlayerId("alice");
    const uint64_t a2 = gb::db::MakePlayerId("alice");
    const uint64_t b  = gb::db::MakePlayerId("bob");
    CHECK(a1 == a2);
    CHECK(a1 != b);
    CHECK(a1 != 0);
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
    r.subject       = "gb.game.2.1";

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
    RouteTable table;
    PlayerRoute r;
    r.player_id = 1001; r.group = 1; r.game_instance = 1; r.epoch = 1;
    std::string err;

    REQUIRE(table.Set(r, err));
    CHECK(table.Size() == 1);
    REQUIRE(table.Get(1001) != nullptr);
    CHECK(table.Get(1001)->epoch == 1);
    CHECK(table.Get(9999) == nullptr);
    CHECK(table.NextEpoch(1001) == 2);
    CHECK(table.NextEpoch(9999) == 1);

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
}

TEST_CASE("route_store 键构造与选项", "[unit]")
{
    gb::db::RouteOptions opts;
    opts.key_prefix = "player_route:";
    opts.ttl_sec    = 3600;
    gb::db::RouteStore store(nullptr, opts);
    CHECK(store.Key(1001) == "player_route:1001");
    CHECK(store.Options().ttl_sec == 3600);
}
