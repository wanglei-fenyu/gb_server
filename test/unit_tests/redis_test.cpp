#include "test_common.h"
#include "middleware/redis/redis_connection.h"
#include "middleware/redis/redis_config.h"
#include <async_simple/coro/SyncAwait.h>

using namespace unit_test;
using namespace gb;

// =====================================================================
// Redis 中间件测试：C++ API + Lua 接口
//
// C++ 侧使用 RedisConnection 直连（hiredis 异步 API + Asio reactor），
// 模式与 test/db_test/redis_test.cpp 一致：
//   - 协程 API（CoSet/CoGet/...）经 async_simple::coro::syncAwait
//     从主线程调用（内部桥接 IoEnv 的 io_context 后台线程）；
//   - 回调 API（AsyncPing）经 WaitValue 桥接（回调在 IO 线程触发）。
// 所有键带 unit_test:cpp 前缀，测试前自清理。
// =====================================================================

static RedisConfig MakeRedisCfg()
{
    RedisConfig cfg;
    cfg.host       = kRedisHost;
    cfg.port       = kRedisPort;
    cfg.password   = kRedisPwd;
    cfg.db_index   = static_cast<int>(kRedisDb);
    cfg.pool_size  = 1;
    cfg.timeout_ms = 5000;
    return cfg;
}

// ── C++ API ──────────────────────────────────────────────────────────

TEST_CASE("Redis C++ API", "[redis][middleware]")
{
    IoEnv env;
    RedisConnection conn(env.io_ctx);
    REQUIRE(conn.Connect(MakeRedisCfg()));
    REQUIRE(conn.IsConnected());

    SECTION("KV：Set / Get / Exists / Del / SetEx / TTL")
    {
        const std::string key = "unit_test:cpp:kv";

        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) >= 0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoSet(key, "hello_cpp")));
        REQUIRE(async_simple::coro::syncAwait(conn.CoGet(key)) == "hello_cpp");
        REQUIRE(async_simple::coro::syncAwait(conn.CoExists(key)));
        REQUIRE_FALSE(async_simple::coro::syncAwait(conn.CoExists("unit_test:cpp:noexist")));

        REQUIRE(async_simple::coro::syncAwait(conn.CoSetEx("unit_test:cpp:ttl", "tmp", 100)));
        auto ttl = async_simple::coro::syncAwait(conn.CoTTL("unit_test:cpp:ttl"));
        REQUIRE(ttl > 0);
        REQUIRE(ttl <= 100);

        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) == 1);
        REQUIRE_FALSE(async_simple::coro::syncAwait(conn.CoExists(key)));
    }

    SECTION("Incr / IncrBy")
    {
        const std::string key = "unit_test:cpp:incr";
        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) >= 0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoIncr(key)) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoIncrBy(key, 5)) == 6);
    }

    SECTION("Hash：HSet / HGet / HLen / HDel")
    {
        const std::string key = "unit_test:cpp:hash";
        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) >= 0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoHSet(key, "title", "hello")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoHGet(key, "title")) == "hello");
        REQUIRE(async_simple::coro::syncAwait(conn.CoHLen(key)) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoHDel(key, "title")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoHLen(key)) == 0);
    }

    SECTION("List：LPush / LLen / LPop / RPush")
    {
        const std::string key = "unit_test:cpp:list";
        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) >= 0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoRPush(key, "a")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoRPush(key, "b")) == 2);
        REQUIRE(async_simple::coro::syncAwait(conn.CoLPush(key, "z")) == 3);
        REQUIRE(async_simple::coro::syncAwait(conn.CoLLen(key)) == 3);
        REQUIRE(async_simple::coro::syncAwait(conn.CoLPop(key)) == "z");
        REQUIRE(async_simple::coro::syncAwait(conn.CoLPop(key)) == "a");
    }

    SECTION("ZSet：ZAdd / ZCard / ZRange / ZScore")
    {
        const std::string key = "unit_test:cpp:zset";
        REQUIRE(async_simple::coro::syncAwait(conn.CoDel(key)) >= 0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoZAdd(key, 10.0, "m_a")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoZAdd(key, 20.0, "m_b")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoZCard(key)) == 2);
        auto members = async_simple::coro::syncAwait(conn.CoZRange(key, 0, -1, false));
        REQUIRE(members.size() == 2);
        REQUIRE(members[0] == "m_a");
        REQUIRE(members[1] == "m_b");
        REQUIRE(async_simple::coro::syncAwait(conn.CoZScore(key, "m_b")) == 20.0);
        REQUIRE(async_simple::coro::syncAwait(conn.CoZRem(key, "m_a")) == 1);
        REQUIRE(async_simple::coro::syncAwait(conn.CoZCard(key)) == 1);
    }

    SECTION("回调风格：AsyncPing / AsyncSet / AsyncGet")
    {
        bool pong = WaitValue<bool>([&](auto cb) {
            conn.AsyncPing([cb = std::move(cb)](RedisError ec, bool ok) mutable {
                cb(ec.ok() && ok);
            });
        });
        REQUIRE(pong);

        const std::string key = "unit_test:cpp:cb";
        bool set_ok = WaitValue<bool>([&](auto cb) {
            conn.AsyncSet(key, "cb_val", [cb = std::move(cb)](RedisError ec) mutable {
                cb(ec.ok());
            });
        });
        REQUIRE(set_ok);

        std::string got = WaitValue<std::string>([&](auto cb) {
            conn.AsyncGet(key, [cb = std::move(cb)](RedisError ec, std::string v) mutable {
                cb(ec.ok() ? std::move(v) : std::string());
            });
        });
        REQUIRE(got == "cb_val");
    }

    conn.Disconnect();
    REQUIRE_FALSE(conn.IsConnected());
}

// ── Lua 接口 ─────────────────────────────────────────────────────────

TEST_CASE("Redis Lua interface", "[redis][middleware][lua]")
{
    load_lua_script("redis_test.lua");

    run_lua_test("redis ping", "test_redis_ping", "redis_state", 8000);
    run_lua_test("redis kv", "test_redis_kv", "redis_state", 8000);
    run_lua_test("redis hash", "test_redis_hash", "redis_state", 8000);
    run_lua_test("redis list", "test_redis_list", "redis_state", 8000);
    run_lua_test("redis zset", "test_redis_zset", "redis_state", 8000);
    run_lua_test("redis incr", "test_redis_incr", "redis_state", 8000);
    run_lua_test("redis expire_ttl", "test_redis_expire_ttl", "redis_state", 8000);
    run_lua_test("redis async_call", "test_redis_async_call", "redis_state", 8000);
    run_lua_test("redis await", "test_redis_await", "redis_state", 8000);
}
