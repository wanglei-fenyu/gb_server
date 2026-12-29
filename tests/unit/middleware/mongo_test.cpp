#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <async_simple/coro/Lazy.h>
#include <functional>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <lua.hpp>
#include <concurrentqueue.h>
#include <condition_variable>
#include <unordered_set>
#include <future>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <coroutine>
#include <type_traits>
#include <climits>
#include <iostream>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cmath>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <async_simple/coro/SyncAwait.h>
#include <sol/sol.hpp>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>
#include <chrono>
#include <utility>
#include <cstdint>

import gb.assembly.middleware;
import gb.middleware.mongodb;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/mongo_test.cpp — MongoDB 中间件纯逻辑单测
//
// 覆盖：
//   - MongoConfig 默认值 / URI 编码 / BuildUri（认证、IPv6、超时参数）
//   - LoadMongoConfig（config.yml 读取、默认值、可选 env、校验失败）
//   - Lua 表 ↔ BSON 转换（int64 精度、数组/文档判定、各 BSON 类型、错误输入）
//   - MongoManager 未初始化时异步接口立即回调 NotInitialized
//   - MongoManager 同步接口 Sync*：未初始化/非法参数直接返回；设 GB_TEST_MONGO_HOST 时实连读写
//   - MongoManager C++ 协程 Co*：未初始化路径 + 实连更新/删除/批量插入/聚合/管道更新/索引管理
//   - 批量写 BulkWrite（混合操作 / 空列表拒绝）与原子读改 findOneAndUpdate·Replace·Delete
// ============================================================================




using namespace testutil;
using namespace bsoncxx::builder::basic;

namespace
{

bsoncxx::document::value MakeDoc(bsoncxx::document::view_or_value v)
{
    return bsoncxx::document::value(v.view());
}

int64_t Num(const bsoncxx::document::view& v, const char* key)
{
    auto e = v[key];
    switch (e.type())
    {
    case bsoncxx::type::k_int32:  return e.get_int32().value;
    case bsoncxx::type::k_int64:  return e.get_int64().value;
    case bsoncxx::type::k_double: return static_cast<int64_t>(e.get_double().value);
    default:                      return -1;
    }
}

} // namespace

TEST_CASE("mongo config: 默认值与 BuildUri", "[unit][mongo]")
{
    gb::MongoConfig c;
    REQUIRE(c.host == "127.0.0.1");
    REQUIRE(c.port == 27017);
    REQUIRE(c.user.empty());
    REQUIRE(c.password.empty());
    REQUIRE(c.pool_size == 4);
    REQUIRE(c.op_threads == 2);
    REQUIRE(c.queue_capacity == 256);
    REQUIRE(c.connect_timeout_ms == 5000);
    REQUIRE(c.server_selection_timeout_ms == 5000);
    REQUIRE(c.socket_timeout_ms == 10000);

    // 配置不含库名：URI 不带 database 路径
    const std::string base = c.BuildUri();
    REQUIRE(base.rfind("mongodb://127.0.0.1:27017/?", 0) == 0);
    CHECK(base.find("connectTimeoutMS=5000") != std::string::npos);
    CHECK(base.find("serverSelectionTimeoutMS=5000") != std::string::npos);
    CHECK(base.find("socketTimeoutMS=10000") != std::string::npos);
    CHECK(base.find("appName=gb_server") != std::string::npos);
    CHECK(base.find("authSource=") == std::string::npos);

    // 认证信息按 RFC 3986 转义，密码含 @ : / % 等特殊字符
    c.user     = "gb user";
    c.password = "p@ss:/w%rd";
    c.auth_source = "admin";
    const std::string auth = c.BuildUri();
    CHECK(auth.find("gb%20user:p%40ss%3A%2Fw%25rd@127.0.0.1:27017/?") != std::string::npos);
    CHECK(auth.find("authSource=admin") != std::string::npos);

    // 裸 IPv6 自动加方括号
    c.user.clear();
    c.password.clear();
    c.host = "::1";
    CHECK(c.BuildUri().rfind("mongodb://[::1]:27017/?", 0) == 0);
    CHECK(gb::MongoUriEncode("a-b._~AZ09") == "a-b._~AZ09");
    CHECK(gb::MongoUriEncode("a b+c") == "a%20b%2Bc");
    CHECK(gb::MongoUriEncode("") == "");
}

TEST_CASE("mongo config: LoadMongoConfig 读取与校验", "[unit][mongo]")
{
    SECTION("完整配置")
    {
        ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "10.0.0.5"
  port: "27018"
  user: "gb"
  password: "secret"
  auth_source: "admin"
  pool_size: 8
  op_threads: 3
  queue_capacity: 128
  connect_timeout_ms: 3000
  server_selection_timeout_ms: 4000
  socket_timeout_ms: 5000
)yml",
                          MinimalEnv());
        std::string err;
        REQUIRE(fix.Load(err));
        gb::MongoConfig cfg;
        REQUIRE(gb::LoadMongoConfig(cfg, err));
        CHECK(cfg.host == "10.0.0.5");
        CHECK(cfg.port == 27018);
        CHECK(cfg.user == "gb");
        CHECK(cfg.password == "secret");
        CHECK(cfg.auth_source == "admin");
        CHECK(cfg.pool_size == 8);
        CHECK(cfg.op_threads == 3);
        CHECK(cfg.queue_capacity == 128);
        CHECK(cfg.connect_timeout_ms == 3000);
        CHECK(cfg.server_selection_timeout_ms == 4000);
        CHECK(cfg.socket_timeout_ms == 5000);
    }

    SECTION("仅 host 时其余字段用默认值")
    {
        ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "127.0.0.1"
)yml",
                          MinimalEnv());
        std::string err;
        REQUIRE(fix.Load(err));
        gb::MongoConfig cfg;
        REQUIRE(gb::LoadMongoConfig(cfg, err));
        CHECK(cfg.host == "127.0.0.1");
        CHECK(cfg.port == 27017);
        CHECK(cfg.pool_size == 4);
        CHECK(cfg.op_threads == 2);
        CHECK(cfg.queue_capacity == 256);
        CHECK(cfg.connect_timeout_ms == 5000);
        CHECK(cfg.server_selection_timeout_ms == 5000);
        CHECK(cfg.socket_timeout_ms == 10000);
    }

    SECTION("GB_MONGO_* 未定义按空串处理 → 视为未启用")
    {
        ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "${GB_MONGO_HOST}"
  port: "${GB_MONGO_PORT}"
  user: "${GB_MONGO_USER}"
  password: "${GB_MONGO_PASSWORD}"
  auth_source: "${GB_MONGO_AUTH_SOURCE}"
)yml",
                          MinimalEnv());
        std::string err;
        REQUIRE(fix.Load(err));
        gb::MongoConfig cfg;
        CHECK_FALSE(gb::LoadMongoConfig(cfg, err));
        CHECK(err.find("mongodb.host") != std::string::npos);
    }

    SECTION("非本机地址缺密码 / user 有值但缺密码 / 端口非法")
    {
        {
            ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "10.0.0.5"
  password: ""
)yml",
                              MinimalEnv());
            std::string err;
            REQUIRE(fix.Load(err));
            gb::MongoConfig cfg;
            CHECK_FALSE(gb::LoadMongoConfig(cfg, err));
            CHECK(err.find("GB_MONGO_PASSWORD") != std::string::npos);
        }
        {
            ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "127.0.0.1"
  user: "gb"
  password: ""
)yml",
                              MinimalEnv());
            std::string err;
            REQUIRE(fix.Load(err));
            gb::MongoConfig cfg;
            CHECK_FALSE(gb::LoadMongoConfig(cfg, err));
            CHECK(err.find("GB_MONGO_PASSWORD") != std::string::npos);
        }
        {
            ConfigFixture fix(MinimalConfigYml() + R"yml(
mongodb:
  host: "127.0.0.1"
  port: "abc"
)yml",
                              MinimalEnv());
            std::string err;
            REQUIRE(fix.Load(err));
            gb::MongoConfig cfg;
            CHECK_FALSE(gb::LoadMongoConfig(cfg, err));
            CHECK(err.find("mongodb.port") != std::string::npos);
        }
    }
}

TEST_CASE("mongo lua_bson: Lua 表 ↔ BSON 往返", "[unit][mongo]")
{
    sol::state L;
    L.open_libraries(sol::lib::base, sol::lib::table);
    L.script(R"lua(
        doc = {
            id = 9007199254740993,   -- > 2^53，验证 int64 不走 double
            name = "alice",
            score = 1.5,
            active = true,
            tags = { "a", "b", "c" },
            nested = { x = 42, empty = {} },
            list = { { k = 1 }, { k = 2 } },
        }
    )lua");

    sol::table tbl = L["doc"];
    sol::stack::push(L, tbl);
    const int idx = lua_gettop(L);
    std::optional<bsoncxx::document::value> bson;
    std::string err;
    REQUIRE(gb::mongo::LuaToBsonDocument(L, idx, bson, err));
    lua_pop(L, 1);
    REQUIRE(bson.has_value());

    const auto view = bson->view();
    auto       id   = view.find("id");
    REQUIRE(id != view.end());
    CHECK(id->type() == bsoncxx::type::k_int64);
    CHECK(id->get_int64().value == 9007199254740993LL);

    auto score = view.find("score");
    REQUIRE(score != view.end());
    CHECK(score->type() == bsoncxx::type::k_double);
    CHECK(score->get_double().value == 1.5);

    auto active = view.find("active");
    REQUIRE(active != view.end());
    CHECK(active->type() == bsoncxx::type::k_bool);
    CHECK(active->get_bool().value);

    auto tags = view.find("tags");
    REQUIRE(tags != view.end());
    CHECK(tags->type() == bsoncxx::type::k_array);
    {
        int n = 0;
        for (const auto& e : tags->get_array().value)
        {
            ++n;
            CHECK(e.type() == bsoncxx::type::k_string);
        }
        CHECK(n == 3);
    }

    auto nested = view.find("nested");
    REQUIRE(nested != view.end());
    CHECK(nested->type() == bsoncxx::type::k_document);
    CHECK(nested->get_document().value.find("x") != nested->get_document().value.end());
    CHECK(nested->get_document().value.find("empty") != nested->get_document().value.end());
    CHECK(nested->get_document().value.find("empty")->type() == bsoncxx::type::k_document);

    // 回转为 Lua 表
    sol::object back_obj = gb::mongo::BsonDocumentToLua(L, view);
    REQUIRE(back_obj.get_type() == sol::type::table);
    sol::table back = back_obj.as<sol::table>();
    CHECK(back.get<int64_t>("id") == 9007199254740993LL);
    CHECK(back.get<std::string>("name") == "alice");
    CHECK(back.get<double>("score") == 1.5);
    CHECK(back.get<bool>("active") == true);
    sol::table back_tags = back["tags"];
    REQUIRE(back_tags.valid());
    CHECK(back_tags.size() == 3);
    CHECK(back_tags[1].get<std::string>() == "a");
    CHECK(back_tags[3].get<std::string>() == "c");
    sol::table back_list = back["list"];
    CHECK(back_list[2]["k"].get<int64_t>() == 2);
}

TEST_CASE("mongo lua_bson: 各 BSON 类型转 Lua 与错误输入", "[unit][mongo]")
{
    sol::state L;
    L.open_libraries(sol::lib::base);

    // 非字符串键 / array-like 顶层 / 不支持的类型 / 嵌套过深
    SECTION("错误输入")
    {
        auto convert = [&](const char* code) -> std::string {
            lua_State* lua = L.lua_state();
            if (luaL_dostring(lua, code) != LUA_OK)
            {
                lua_pop(lua, 1);
                return "lua error";
            }
            std::optional<bsoncxx::document::value> out;
            std::string err_out;
            const bool ok = gb::mongo::LuaToBsonDocument(lua, -1, out, err_out);
            lua_pop(lua, 1);
            return ok ? "" : err_out;
        };
        const std::string arr_err  = convert("return { 1, 2, 3 }");
        const std::string func_err = convert("return { f = function() end }");
        const std::string key_err  = convert("return { [1] = 1, a = 2 }");
        CHECK(arr_err.find("array-like") != std::string::npos);
        CHECK(func_err.find("unsupported") != std::string::npos);
        CHECK(key_err.find("key must be string") != std::string::npos);
    }

    // ObjectId / Date / Decimal128 / Binary / Regex / Timestamp / Null / Int32
    auto oid = bsoncxx::oid("507f1f77bcf86cd799439011");
    using namespace bsoncxx::builder::basic;
    auto doc = make_document(
        kvp("oid", oid),
        kvp("date", bsoncxx::types::b_date{std::chrono::milliseconds{1700000000123LL}}),
        kvp("dec", bsoncxx::decimal128("123.45")),
        kvp("bin", bsoncxx::types::b_binary{bsoncxx::binary_sub_type::k_binary, 3,
                                            reinterpret_cast<const uint8_t*>("abc")}),
        kvp("re", bsoncxx::types::b_regex{"^a.*", "i"}),
        kvp("ts", bsoncxx::types::b_timestamp{7, 42}), // {increment, timestamp}
        kvp("i32", bsoncxx::types::b_int32{123}),
        kvp("nil", bsoncxx::types::b_null{}));

    sol::object obj = gb::mongo::BsonDocumentToLua(L.lua_state(), doc.view());
    REQUIRE(obj.get_type() == sol::type::table);
    sol::table t = obj.as<sol::table>();
    CHECK(t.get<std::string>("oid") == "507f1f77bcf86cd799439011");
    CHECK(t.get<int64_t>("date") == 1700000000123LL);
    CHECK(t.get<std::string>("dec") == "123.45");
    CHECK(t.get<std::string>("bin") == "abc");
    sol::table re_tbl = t["re"];
    CHECK(re_tbl.get<std::string>("regex") == "^a.*");
    CHECK(re_tbl.get<std::string>("options") == "i");
    sol::table ts_tbl = t["ts"];
    CHECK(ts_tbl.get<int64_t>("timestamp") == 42);
    CHECK(ts_tbl.get<int64_t>("increment") == 7);
    CHECK(t.get<int64_t>("i32") == 123);
    CHECK(t["nil"] == sol::lua_nil);
}

TEST_CASE("mongo config: 库名与集合名校验", "[unit][mongo]")
{
    std::string err;
    CHECK(gb::ValidateDatabaseName("gb_game", err));
    CHECK(gb::ValidateDatabaseName("activity_2026", err));
    CHECK_FALSE(gb::ValidateDatabaseName("", err));
    CHECK(err.find("empty") != std::string::npos);
    CHECK_FALSE(gb::ValidateDatabaseName(std::string(64, 'a'), err));
    CHECK(err.find("too long") != std::string::npos);
    for (const char* bad : {"a/b", "a.b", "a b", "a\"b", "a$b", "a*b", "a:b"})
    {
        CHECK_FALSE(gb::ValidateDatabaseName(bad, err));
        CHECK(err.find("illegal") != std::string::npos);
    }

    CHECK(gb::ValidateCollectionName("items", err));
    CHECK(gb::ValidateCollectionName("player_saves.v2", err)); // 集合名允许点号
    CHECK_FALSE(gb::ValidateCollectionName("", err));
    CHECK(err.find("empty") != std::string::npos);
    CHECK_FALSE(gb::ValidateCollectionName("a$b", err));
    CHECK(err.find("$") != std::string::npos);
    CHECK_FALSE(gb::ValidateCollectionName("system.users", err));
    CHECK(err.find("system.") != std::string::npos);
}

TEST_CASE("mongo manager: 未初始化时立即回调 NotInitialized", "[unit][mongo]")
{
    auto* mgr = gb::MongoManager::Instance();
    mgr->Shutdown(); // 确保干净状态（幂等）
    CHECK_FALSE(mgr->IsInitialized());
    CHECK_FALSE(mgr->IsConnected());

    // 非法配置不建池
    std::string err;
    gb::MongoConfig bad;
    bad.host = "";
    const bool init_ok = mgr->Init(bad, err);
    CHECK_FALSE(init_ok);
    CHECK(err.find("host") != std::string::npos);

    // 未初始化 + 合法 db/coll → NotInitialized（库名由调用方显式传入）
    bool            called = false;
    gb::MongoStatus st;
    auto f = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1})));
    mgr->AsyncFindOne("game", "c", std::move(f), {},
                      [&](gb::MongoStatus status, std::optional<bsoncxx::document::value>) {
                          called = true;
                          st     = std::move(status);
                      });
    CHECK(called);
    CHECK(st.code == gb::MongoError::NotInitialized);
    CHECK_FALSE(st.ok());

    bool            ping_called = false;
    gb::MongoStatus ping_st;
    mgr->AsyncPing([&](gb::MongoStatus status) {
        ping_called = true;
        ping_st     = std::move(status);
    });
    CHECK(ping_called);
    CHECK(ping_st.code == gb::MongoError::NotInitialized);

    // db / coll 非法在入队前就立即回调 InvalidArg（不受是否建连影响）
    auto expect_invalid = [&](const std::string& db, const std::string& coll,
                              const char* expect_msg) {
        bool got_called = false;
        gb::MongoStatus got_st;
        auto doc = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1})));
        mgr->AsyncFindOne(db, coll, std::move(doc), {},
                          [&](gb::MongoStatus status, std::optional<bsoncxx::document::value>) {
                              got_called = true;
                              got_st     = std::move(status);
                          });
        CHECK(got_called);
        CHECK(got_st.code == gb::MongoError::InvalidArg);
        CHECK(got_st.message.find(expect_msg) != std::string::npos);
    };
    expect_invalid("", "c", "empty");
    expect_invalid("bad/db", "c", "illegal");
    expect_invalid("game", "", "empty");
    expect_invalid("game", "a$b", "$");
    expect_invalid("game", "system.x", "system.");

    // RunCommand / Delete / Insert 的 db 校验同样生效
    bool del_called = false;
    gb::MongoStatus del_st;
    mgr->AsyncDeleteOne("", "c", MakeDoc(make_document(kvp("_id", 1))),
                        [&](gb::MongoStatus status, int64_t) {
                            del_called = true;
                            del_st     = std::move(status);
                        });
    CHECK(del_called);
    CHECK(del_st.code == gb::MongoError::InvalidArg);

    bool cmd_called = false;
    gb::MongoStatus cmd_st;
    mgr->AsyncRunCommand("bad db", MakeDoc(make_document(kvp("ping", 1))),
                         [&](gb::MongoStatus status, std::optional<bsoncxx::document::value>) {
                             cmd_called = true;
                             cmd_st     = std::move(status);
                         });
    CHECK(cmd_called);
    CHECK(cmd_st.code == gb::MongoError::InvalidArg);
}

TEST_CASE("mongo manager: 同步接口未初始化/非法参数直接返回", "[unit][mongo]")
{
    auto* mgr = gb::MongoManager::Instance();
    mgr->Shutdown();
    CHECK_FALSE(mgr->IsInitialized());

    // 未初始化 → NotInitialized（同步返回，不阻塞）
    CHECK(mgr->SyncPing().code == gb::MongoError::NotInitialized);

    auto ins = mgr->SyncInsertOne("game", "c",
                                  MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))));
    CHECK(ins.first.code == gb::MongoError::NotInitialized);
    CHECK_FALSE(ins.second);

    auto find = mgr->SyncFindOne("game", "c",
                                 MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))));
    CHECK(find.first.code == gb::MongoError::NotInitialized);
    CHECK_FALSE(find.second.has_value());

    auto many = mgr->SyncFind("game", "c", MakeDoc(make_document()));
    CHECK(many.first.code == gb::MongoError::NotInitialized);
    CHECK(many.second.empty());

    auto cnt = mgr->SyncCount("game", "c", MakeDoc(make_document()));
    CHECK(cnt.first.code == gb::MongoError::NotInitialized);
    CHECK(cnt.second == 0);

    auto upd = mgr->SyncUpdateOne("game", "c", MakeDoc(make_document()),
                                  MakeDoc(make_document(kvp("$set", make_document(kvp("a", 1))))));
    CHECK(upd.first.code == gb::MongoError::NotInitialized);

    auto upm = mgr->SyncUpdateMany("game", "c", MakeDoc(make_document()),
                                   MakeDoc(make_document(kvp("$set", make_document(kvp("a", 1))))));
    CHECK(upm.first.code == gb::MongoError::NotInitialized);

    auto rep = mgr->SyncReplaceOne("game", "c", MakeDoc(make_document()),
                                   MakeDoc(make_document(kvp("a", 1))));
    CHECK(rep.first.code == gb::MongoError::NotInitialized);

    auto ups = mgr->SyncUpsert("game", "c", MakeDoc(make_document()),
                               MakeDoc(make_document(kvp("$set", make_document(kvp("a", 1))))));
    CHECK(ups.first.code == gb::MongoError::NotInitialized);

    auto del1 = mgr->SyncDeleteOne("game", "c", MakeDoc(make_document()));
    CHECK(del1.first.code == gb::MongoError::NotInitialized);
    auto delm = mgr->SyncDeleteMany("game", "c", MakeDoc(make_document()));
    CHECK(delm.first.code == gb::MongoError::NotInitialized);

    auto cmd = mgr->SyncRunCommand("game", MakeDoc(make_document(kvp("ping", 1))));
    CHECK(cmd.first.code == gb::MongoError::NotInitialized);
    CHECK_FALSE(cmd.second.has_value());

    // 非法 db/coll 先于连接检查返回 InvalidArg
    auto bad_coll = mgr->SyncInsertOne("game", "a$b", MakeDoc(make_document()));
    CHECK(bad_coll.first.code == gb::MongoError::InvalidArg);
    CHECK(bad_coll.first.message.find("$") != std::string::npos);

    auto bad_db = mgr->SyncFindOne("bad/db", "c", MakeDoc(make_document()));
    CHECK(bad_db.first.code == gb::MongoError::InvalidArg);
    CHECK(bad_db.first.message.find("illegal") != std::string::npos);

    auto bad_cmd = mgr->SyncRunCommand("bad db", MakeDoc(make_document(kvp("ping", 1))));
    CHECK(bad_cmd.first.code == gb::MongoError::InvalidArg);
    CHECK_FALSE(bad_cmd.second.has_value());
}

TEST_CASE("mongo manager: 同步接口实连读写", "[unit][mongo]")
{
    const char* host = std::getenv("GB_TEST_MONGO_HOST");
    if (!host || !*host)
    {
        WARN("GB_TEST_MONGO_HOST 未设置，跳过同步接口实连测试");
        return;
    }

    gb::MongoConfig cfg;
    cfg.host = host;
    if (const char* v = std::getenv("GB_TEST_MONGO_PORT"); v && *v)
        cfg.port = std::stoi(v);
    if (const char* v = std::getenv("GB_TEST_MONGO_USER"); v && *v)
        cfg.user = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_PASSWORD"); v && *v)
        cfg.password = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_AUTH_SOURCE"); v && *v)
        cfg.auth_source = v;

    auto* mgr = gb::MongoManager::Instance();
    mgr->Shutdown();
    std::string err;
    REQUIRE(mgr->Init(cfg, err));
    REQUIRE(mgr->SyncPing().ok());

    const std::string db = "gb_sync_unit_test";
    // 清理历史数据
    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));

    // insert + findOne
    auto ins = mgr->SyncInsertOne(
        db, "items", MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}),
                                           kvp("v", "a"), kvp("g", "x"))));
    REQUIRE(ins.first.ok());
    CHECK(ins.second);

    auto one = mgr->SyncFindOne(db, "items",
                                MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))));
    REQUIRE(one.first.ok());
    REQUIRE(one.second.has_value());
    CHECK(one.second->view()["v"].get_string().value == "a");

    // find（排序 + limit）
    REQUIRE(mgr->SyncInsertOne(
                db, "items", MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2}),
                                                   kvp("v", "b"), kvp("g", "x"))))
                .first.ok());
    gb::MongoFindOptions opts;
    opts.sort = MakeDoc(make_document(kvp("_id", -1)));
    opts.limit = 1;
    auto list  = mgr->SyncFind(db, "items", MakeDoc(make_document()), opts);
    REQUIRE(list.first.ok());
    REQUIRE(list.second.size() == 1);
    CHECK(list.second[0].view()["_id"].get_int32().value == 2);

    // count
    auto cnt = mgr->SyncCount(db, "items", MakeDoc(make_document(kvp("g", "x"))));
    REQUIRE(cnt.first.ok());
    CHECK(cnt.second == 2);

    // updateOne / updateMany
    auto upd = mgr->SyncUpdateOne(db, "items",
                                  MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))),
                                  MakeDoc(make_document(kvp("$set", make_document(kvp("v", "a2"))))));
    REQUIRE(upd.first.ok());
    CHECK(upd.second.matched == 1);
    CHECK(upd.second.modified == 1);
    CHECK_FALSE(upd.second.upserted);

    auto upm = mgr->SyncUpdateMany(db, "items", MakeDoc(make_document(kvp("g", "x"))),
                                   MakeDoc(make_document(kvp("$inc", make_document(kvp("n", 1))))));
    REQUIRE(upm.first.ok());
    CHECK(upm.second.matched == 2);
    CHECK(upm.second.modified == 2);

    // replaceOne + upsert
    auto rep = mgr->SyncReplaceOne(
        db, "items", MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2}))),
        MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2}), kvp("v", "replaced"))));
    REQUIRE(rep.first.ok());
    CHECK(rep.second.matched == 1);
    CHECK(rep.second.modified == 1);

    auto ups = mgr->SyncUpsert(db, "items",
                               MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{3}))),
                               MakeDoc(make_document(kvp("$set", make_document(kvp("v", "upserted"))))));
    REQUIRE(ups.first.ok());
    CHECK(ups.second.upserted);

    // runCommand
    auto cmd = mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("ping", 1))));
    REQUIRE(cmd.first.ok());
    REQUIRE(cmd.second.has_value());
    CHECK(cmd.second->view()["ok"].get_double().value == 1.0);

    // deleteOne / deleteMany
    auto del1 = mgr->SyncDeleteOne(db, "items",
                                   MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{3}))));
    REQUIRE(del1.first.ok());
    CHECK(del1.second == 1);

    auto delm = mgr->SyncDeleteMany(db, "items", MakeDoc(make_document(kvp("g", "x"))));
    REQUIRE(delm.first.ok());
    CHECK(delm.second == 2);

    // 重复键错误走 MongoError::DriverError
    REQUIRE(mgr->SyncInsertOne(db, "items",
                               MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{9}))))
                .first.ok());
    auto dup = mgr->SyncInsertOne(db, "items",
                                  MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{9}))));
    CHECK(dup.first.code == gb::MongoError::DriverError);
    CHECK_FALSE(dup.second);
    CHECK_FALSE(dup.first.message.empty());

    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));
    mgr->Shutdown();
}

TEST_CASE("mongo manager: C++ 协程接口", "[unit][mongo]")
{
    auto* mgr = gb::MongoManager::Instance();
    mgr->Shutdown();
    CHECK_FALSE(mgr->IsInitialized());

    // 未初始化 → 协程立即返回 NotInitialized
    auto ping_st = async_simple::coro::syncAwait(mgr->CoPing());
    CHECK(ping_st.code == gb::MongoError::NotInitialized);
    auto upm = async_simple::coro::syncAwait(mgr->CoUpdateMany(
        "game", "c", MakeDoc(make_document()),
        MakeDoc(make_document(kvp("$set", make_document(kvp("a", 1)))))));
    CHECK(upm.first.code == gb::MongoError::NotInitialized);
    auto delm = async_simple::coro::syncAwait(
        mgr->CoDeleteMany("game", "c", MakeDoc(make_document())));
    CHECK(delm.first.code == gb::MongoError::NotInitialized);

    const char* host = std::getenv("GB_TEST_MONGO_HOST");
    if (!host || !*host)
    {
        WARN("GB_TEST_MONGO_HOST 未设置，跳过协程接口实连测试");
        return;
    }

    gb::MongoConfig cfg;
    cfg.host = host;
    if (const char* v = std::getenv("GB_TEST_MONGO_PORT"); v && *v)
        cfg.port = std::stoi(v);
    if (const char* v = std::getenv("GB_TEST_MONGO_USER"); v && *v)
        cfg.user = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_PASSWORD"); v && *v)
        cfg.password = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_AUTH_SOURCE"); v && *v)
        cfg.auth_source = v;

    std::string err;
    REQUIRE(mgr->Init(cfg, err));
    const std::string db = "gb_coro_unit_test";
    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));

    for (int i = 1; i <= 3; ++i)
    {
        auto ins = async_simple::coro::syncAwait(mgr->CoInsertOne(
            db, "items", MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{i}),
                                               kvp("g", "x"), kvp("n", 0)))));
        REQUIRE(ins.first.ok());
        CHECK(ins.second);
    }

    auto upm2 = async_simple::coro::syncAwait(mgr->CoUpdateMany(
        db, "items", MakeDoc(make_document(kvp("g", "x"))),
        MakeDoc(make_document(kvp("$inc", make_document(kvp("n", 1)))))));
    REQUIRE(upm2.first.ok());
    CHECK(upm2.second.matched == 3);
    CHECK(upm2.second.modified == 3);

    auto delm2 = async_simple::coro::syncAwait(
        mgr->CoDeleteMany(db, "items", MakeDoc(make_document(kvp("g", "x")))));
    REQUIRE(delm2.first.ok());
    CHECK(delm2.second == 3);

    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));
    mgr->Shutdown();
}

TEST_CASE("mongo manager: 批量插入/聚合/管道更新/索引管理", "[unit][mongo]")
{
    const char* host = std::getenv("GB_TEST_MONGO_HOST");
    if (!host || !*host)
    {
        WARN("GB_TEST_MONGO_HOST 未设置，跳过扩展接口实连测试");
        return;
    }

    gb::MongoConfig cfg;
    cfg.host = host;
    if (const char* v = std::getenv("GB_TEST_MONGO_PORT"); v && *v)
        cfg.port = std::stoi(v);
    if (const char* v = std::getenv("GB_TEST_MONGO_USER"); v && *v)
        cfg.user = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_PASSWORD"); v && *v)
        cfg.password = v;
    if (const char* v = std::getenv("GB_TEST_MONGO_AUTH_SOURCE"); v && *v)
        cfg.auth_source = v;

    auto* mgr = gb::MongoManager::Instance();
    mgr->Shutdown();
    std::string err;
    REQUIRE(mgr->Init(cfg, err));

    const std::string db = "gb_ext_unit_test";
    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));

    // ── InsertMany ──────────────────────────────────────────────────────
    std::vector<bsoncxx::document::value> docs;
    for (int i = 1; i <= 4; ++i)
        docs.push_back(MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{i}),
                                             kvp("grp", "a"),
                                             kvp("score", bsoncxx::types::b_int32{i * 10}))));
    auto im = mgr->SyncInsertMany(db, "items", std::move(docs));
    REQUIRE(im.first.ok());
    CHECK(im.second.inserted == 4);
    REQUIRE(im.second.ids.size() == 4);
    CHECK(im.second.ids[0] == "1");

    // 空列表在客户端校验阶段直接拒绝
    auto im_empty = mgr->SyncInsertMany(db, "items", {});
    CHECK(im_empty.first.code == gb::MongoError::InvalidArg);

    // ── Aggregate（$match + $group）─────────────────────────────────────
    auto pipeline = make_array(
        make_document(kvp("$match", make_document(kvp("score", make_document(kvp("$gte", 20)))))),
        make_document(kvp("$group", make_document(kvp("_id", "$grp"),
                                                  kvp("total", make_document(kvp("$sum", "$score")))))));
    auto agg = mgr->SyncAggregate(db, "items", std::move(pipeline));
    REQUIRE(agg.first.ok());
    REQUIRE(agg.second.size() == 1);
    CHECK(Num(agg.second[0].view(), "total") == 90); // 20+30+40

    // ── 管道更新（$set + $add）───────────────────────────────────────────
    auto upd_pipe = make_array(make_document(
        kvp("$set", make_document(kvp("score",
                                      make_document(kvp("$add", make_array("$score", 1))))))));
    auto upm = mgr->SyncUpdateManyPipeline(db, "items", MakeDoc(make_document(kvp("grp", "a"))),
                                           std::move(upd_pipe));
    REQUIRE(upm.first.ok());
    CHECK(upm.second.matched == 4);
    CHECK(upm.second.modified == 4);
    auto check = mgr->SyncFindOne(db, "items",
                                  MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))));
    REQUIRE(check.first.ok());
    REQUIRE(check.second.has_value());
    CHECK(Num(check.second->view(), "score") == 11);

    // ── 索引管理：批量创建 / 列举 / 唯一约束 / 删除 / 删集合 ──────────────
    std::vector<gb::MongoIndexSpec> specs;
    specs.emplace_back(MakeDoc(make_document(kvp("score", -1))), "idx_score", true, false);
    specs.emplace_back(MakeDoc(make_document(kvp("grp", 1))), "idx_grp");
    CHECK(mgr->SyncCreateIndexes(db, "items", std::move(specs)).ok());

    auto listed = mgr->SyncListIndexes(db, "items");
    REQUIRE(listed.first.ok());
    bool has_score = false, has_grp = false;
    for (const auto& doc : listed.second)
    {
        const auto name = doc.view()["name"].get_string().value;
        if (name == "idx_score")
            has_score = true;
        if (name == "idx_grp")
            has_grp = true;
    }
    CHECK(has_score);
    CHECK(has_grp);

    // 唯一索引 idx_score 拦截重复 score（21 已存在）
    auto dup = mgr->SyncInsertOne(db, "items",
                                  MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{99}),
                                                        kvp("score", bsoncxx::types::b_int32{21}))));
    CHECK(dup.first.code == gb::MongoError::DriverError);

    CHECK(mgr->SyncDropIndex(db, "items", "idx_score").ok());
    listed = mgr->SyncListIndexes(db, "items");
    REQUIRE(listed.first.ok());
    for (const auto& doc : listed.second)
        CHECK(doc.view()["name"].get_string().value != "idx_score");

    // ── 协程接口：批量插入 / 聚合 / 管道更新 / 索引 / 命令 ────────────────
    std::vector<bsoncxx::document::value> coro_docs;
    for (int i = 1; i <= 2; ++i)
        coro_docs.push_back(MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{i}),
                                                  kvp("k", "v"))));
    auto cim = async_simple::coro::syncAwait(mgr->CoInsertMany(db, "coro", std::move(coro_docs)));
    REQUIRE(cim.first.ok());
    CHECK(cim.second.inserted == 2);

    auto cagg = async_simple::coro::syncAwait(mgr->CoAggregate(
        db, "coro", make_array(make_document(kvp("$match", make_document()))), {}));
    REQUIRE(cagg.first.ok());
    CHECK(cagg.second.size() == 2);

    auto cup = async_simple::coro::syncAwait(mgr->CoUpdateManyPipeline(
        db, "coro", MakeDoc(make_document()),
        make_array(make_document(kvp("$set", make_document(kvp("tag", "x")))))));
    REQUIRE(cup.first.ok());
    CHECK(cup.second.modified == 2);

    auto cidx = async_simple::coro::syncAwait(mgr->CoCreateIndex(
        db, "coro", gb::MongoIndexSpec(MakeDoc(make_document(kvp("tag", 1))), "idx_tag")));
    CHECK(cidx.ok());
    auto cli = async_simple::coro::syncAwait(mgr->CoListIndexes(db, "coro"));
    REQUIRE(cli.first.ok());
    CHECK(cli.second.size() >= 2);
    CHECK(async_simple::coro::syncAwait(mgr->CoDropIndex(db, "coro", "idx_tag")).ok());

    auto ccmd = async_simple::coro::syncAwait(
        mgr->CoRunCommand(db, MakeDoc(make_document(kvp("ping", 1)))));
    REQUIRE(ccmd.first.ok());
    REQUIRE(ccmd.second.has_value());
    CHECK(ccmd.second->view()["ok"].get_double().value == 1.0);

    CHECK(async_simple::coro::syncAwait(mgr->CoDropCollection(db, "coro")).ok());
    CHECK(async_simple::coro::syncAwait(mgr->CoDropCollection(db, "items")).ok());

    // ── 批量写：insert/update/pipeline update/replace/delete 一次往返 ──────
    std::vector<gb::MongoBulkOp> bops;
    for (int i = 1; i <= 3; ++i)
    {
        gb::MongoBulkOp op;
        op.kind = gb::MongoBulkOpKind::InsertOne;
        op.doc  = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{i}),
                                        kvp("v", bsoncxx::types::b_int32{i * 10})));
        bops.push_back(std::move(op));
    }
    {
        gb::MongoBulkOp op;
        op.kind   = gb::MongoBulkOpKind::UpdateOne;
        op.filter = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1})));
        op.update = MakeDoc(make_document(kvp("$set", make_document(kvp("tag", "a")))));
        bops.push_back(std::move(op));
    }
    {
        // pipeline 更新：所有文档 v 加 1
        gb::MongoBulkOp op;
        op.kind     = gb::MongoBulkOpKind::UpdateMany;
        op.filter   = MakeDoc(make_document());
        op.pipeline = make_array(make_document(
            kvp("$set", make_document(kvp("v", make_document(kvp("$add", make_array("$v", 1))))))));
        bops.push_back(std::move(op));
    }
    {
        gb::MongoBulkOp op;
        op.kind   = gb::MongoBulkOpKind::ReplaceOne;
        op.filter = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2})));
        op.doc    = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2}),
                                          kvp("v", bsoncxx::types::b_int32{99})));
        bops.push_back(std::move(op));
    }
    {
        gb::MongoBulkOp op;
        op.kind   = gb::MongoBulkOpKind::DeleteOne;
        op.filter = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{3})));
        bops.push_back(std::move(op));
    }
    auto bw = mgr->SyncBulkWrite(db, "bulk", std::move(bops));
    REQUIRE(bw.first.ok());
    CHECK(bw.second.inserted == 3);
    CHECK(bw.second.matched == 5);  // updateOne(1) + updateMany(3) + replaceOne(1)
    CHECK(bw.second.modified == 5);
    CHECK(bw.second.deleted == 1);
    CHECK(bw.second.upserted == 0);

    auto bv1 = mgr->SyncFindOne(db, "bulk",
                                MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{1}))));
    REQUIRE(bv1.second.has_value());
    CHECK(Num(bv1.second->view(), "v") == 11);
    CHECK(std::string(bv1.second->view()["tag"].get_string().value) == "a");
    auto bv2 = mgr->SyncFindOne(db, "bulk",
                                MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{2}))));
    REQUIRE(bv2.second.has_value());
    CHECK(Num(bv2.second->view(), "v") == 99);
    auto bcnt = mgr->SyncCount(db, "bulk", MakeDoc(make_document()));
    CHECK(bcnt.second == 2);

    // 空操作列表在客户端校验阶段拒绝
    auto bw_empty = mgr->SyncBulkWrite(db, "bulk", {});
    CHECK(bw_empty.first.code == gb::MongoError::InvalidArg);

    // 协程批量写：upsert 插入 + deleteMany 清除
    std::vector<gb::MongoBulkOp> cops;
    {
        gb::MongoBulkOp op;
        op.kind   = gb::MongoBulkOpKind::UpdateOne;
        op.filter = MakeDoc(make_document(kvp("_id", bsoncxx::types::b_int32{7})));
        op.update = MakeDoc(make_document(kvp("$set", make_document(kvp("x", 1)))));
        op.upsert = true;
        cops.push_back(std::move(op));
    }
    {
        gb::MongoBulkOp op;
        op.kind   = gb::MongoBulkOpKind::DeleteMany;
        op.filter = MakeDoc(make_document());
        cops.push_back(std::move(op));
    }
    auto cbw = async_simple::coro::syncAwait(
        mgr->CoBulkWrite(db, "bulk", std::move(cops), true));
    REQUIRE(cbw.first.ok());
    CHECK(cbw.second.upserted == 1);
    CHECK(cbw.second.deleted == 3); // 2 条已有 + 本次 upsert 的 1 条
    CHECK(async_simple::coro::syncAwait(mgr->CoDropCollection(db, "bulk")).ok());

    // ── 原子读改：findOneAndUpdate / Replace / Delete ────────────────────
    auto f1ins = mgr->SyncInsertOne(
        db, "f1", MakeDoc(make_document(kvp("_id", "k"), kvp("n", bsoncxx::types::b_int32{5}))));
    REQUIRE(f1ins.first.ok());

    gb::MongoFindOneAndModifyOptions after_opts;
    after_opts.return_after = true;
    auto fou = mgr->SyncFindOneAndUpdate(
        db, "f1", MakeDoc(make_document(kvp("_id", "k"))),
        MakeDoc(make_document(kvp("$inc", make_document(kvp("n", 1))))), after_opts);
    REQUIRE(fou.first.ok());
    REQUIRE(fou.second.has_value());
    CHECK(Num(fou.second->view(), "n") == 6);

    // 默认返回改前文档（当前 n=6 → 改后 7）
    auto fou_before = mgr->SyncFindOneAndUpdate(
        db, "f1", MakeDoc(make_document(kvp("_id", "k"))),
        MakeDoc(make_document(kvp("$inc", make_document(kvp("n", 1))))), {});
    REQUIRE(fou_before.first.ok());
    REQUIRE(fou_before.second.has_value());
    CHECK(Num(fou_before.second->view(), "n") == 6);

    // pipeline 更新（+10，改后返回 n=17）
    auto foup = mgr->SyncFindOneAndUpdatePipeline(
        db, "f1", MakeDoc(make_document(kvp("_id", "k"))),
        make_array(make_document(kvp(
            "$set", make_document(kvp("n", make_document(kvp("$add", make_array("$n", 10)))))))),
        after_opts);
    REQUIRE(foup.first.ok());
    REQUIRE(foup.second.has_value());
    CHECK(Num(foup.second->view(), "n") == 17);

    // upsert 未命中时插入（改后返回）
    gb::MongoFindOneAndModifyOptions up_opts;
    up_opts.return_after = true;
    up_opts.upsert       = true;
    auto fou_up = mgr->SyncFindOneAndUpdate(
        db, "f1", MakeDoc(make_document(kvp("_id", "missing"))),
        MakeDoc(make_document(kvp("$set", make_document(kvp("n", 1))))), up_opts);
    REQUIRE(fou_up.first.ok());
    REQUIRE(fou_up.second.has_value());
    CHECK(Num(fou_up.second->view(), "n") == 1);

    // findOneAndReplace：默认返回替换前文档
    auto frp = mgr->SyncFindOneAndReplace(
        db, "f1", MakeDoc(make_document(kvp("_id", "missing"))),
        MakeDoc(make_document(kvp("_id", "missing"), kvp("n", bsoncxx::types::b_int32{42}))), {});
    REQUIRE(frp.first.ok());
    REQUIRE(frp.second.has_value());
    CHECK(Num(frp.second->view(), "n") == 1);
    auto frp_check = mgr->SyncFindOne(db, "f1",
                                      MakeDoc(make_document(kvp("_id", "missing"))));
    REQUIRE(frp_check.second.has_value());
    CHECK(Num(frp_check.second->view(), "n") == 42);

    // findOneAndDelete：返回被删文档；再次删除无匹配返回 nullopt
    auto fdel = mgr->SyncFindOneAndDelete(db, "f1", MakeDoc(make_document(kvp("_id", "k"))), {});
    REQUIRE(fdel.first.ok());
    REQUIRE(fdel.second.has_value());
    CHECK(Num(fdel.second->view(), "n") == 17);
    auto fdel_miss = mgr->SyncFindOneAndDelete(db, "f1",
                                               MakeDoc(make_document(kvp("_id", "k"))), {});
    REQUIRE(fdel_miss.first.ok());
    CHECK(!fdel_miss.second.has_value());

    // 协程原子读改
    auto cf = async_simple::coro::syncAwait(mgr->CoFindOneAndUpdate(
        db, "f1", MakeDoc(make_document(kvp("_id", "missing"))),
        MakeDoc(make_document(kvp("$inc", make_document(kvp("n", 1))))), after_opts));
    REQUIRE(cf.first.ok());
    REQUIRE(cf.second.has_value());
    CHECK(Num(cf.second->view(), "n") == 43);

    auto cfrep = async_simple::coro::syncAwait(mgr->CoFindOneAndReplace(
        db, "f1", MakeDoc(make_document(kvp("_id", "missing"))),
        MakeDoc(make_document(kvp("_id", "missing"), kvp("n", bsoncxx::types::b_int32{7}))), {}));
    REQUIRE(cfrep.first.ok());
    REQUIRE(cfrep.second.has_value());
    CHECK(Num(cfrep.second->view(), "n") == 43);

    auto cfdel = async_simple::coro::syncAwait(
        mgr->CoFindOneAndDelete(db, "f1", MakeDoc(make_document(kvp("_id", "missing"))), {}));
    REQUIRE(cfdel.first.ok());
    REQUIRE(cfdel.second.has_value());
    CHECK(Num(cfdel.second->view(), "n") == 7);

    CHECK(async_simple::coro::syncAwait(mgr->CoDropCollection(db, "f1")).ok());

    (void)mgr->SyncRunCommand(db, MakeDoc(make_document(kvp("dropDatabase", 1))));
    mgr->Shutdown();
}
