#include "test_common.h"
#include "middleware/postgres/pg_connection.h"
#include "middleware/postgres/db_config.h"
#include "middleware/postgres/db_result.h"
#include <async_simple/coro/SyncAwait.h>

using namespace unit_test;

// =====================================================================
// PostgreSQL 中间件测试：C++ API + Lua 接口
//
// C++ 侧使用 gb::PgConnection 直连（libpq 非阻塞模式 + Asio reactor），
// 模式与 test/db_test/pg_test.cpp 一致：所有 API 为 Lazy<T>，
// 经 async_simple::coro::syncAwait 从主线程调用（内部桥接 IoEnv 的
// io_context 后台线程）。
// 测试使用独立表 unit_test_cpp，每次运行前自清理。
// =====================================================================

static gb::DbConfig MakePgCfg()
{
    gb::DbConfig cfg;
    cfg.host     = kPgHost;
    cfg.port     = kPgPort;
    cfg.user     = kPgUser;
    cfg.password = kPgPwd;
    cfg.database = kPgDatabase;
    cfg.use_ssl  = false;
    return cfg;
}

namespace
{
/// 建表（幂等）。
void EnsureTable(gb::PgConnection& conn)
{
    async_simple::coro::syncAwait(conn.Execute(
        "CREATE TABLE IF NOT EXISTS unit_test_cpp ("
        "  id SERIAL PRIMARY KEY,"
        "  name TEXT NOT NULL,"
        "  score INTEGER DEFAULT 0"
        ")"));
}

/// 清空表数据。
void CleanTable(gb::PgConnection& conn)
{
    async_simple::coro::syncAwait(conn.Execute("DELETE FROM unit_test_cpp"));
}

/// 查询表内行数。
uint64_t CountRows(gb::PgConnection& conn)
{
    auto res = async_simple::coro::syncAwait(
        conn.Query("SELECT COUNT(*) AS n FROM unit_test_cpp"));
    REQUIRE(res.is_ok());
    if (res.has_next())
    {
        auto row = res.next();
        return static_cast<uint64_t>(row["n"].as_int64());
    }
    return 0;
}
} // namespace

// ── C++ API ──────────────────────────────────────────────────────────

TEST_CASE("PostgreSQL C++ API", "[pgsql][middleware]")
{
    IoEnv env;
    // PgConnection 内部用 shared_from_this() 持有异步操作，
    // 必须以 shared_ptr 形式创建。
    auto conn = std::make_shared<gb::PgConnection>(env.io_ctx);

    REQUIRE(async_simple::coro::syncAwait(conn->Connect(MakePgCfg())));
    REQUIRE(conn->IsConnected());

    EnsureTable(*conn);
    CleanTable(*conn);

    SECTION("Execute + 参数化 Query")
    {
        auto ins = async_simple::coro::syncAwait(conn->Query(
            "INSERT INTO unit_test_cpp (name, score) VALUES ($1, $2), ($3, $4)",
            {gb::DbValue("alice"), gb::DbValue(100), gb::DbValue("bob"), gb::DbValue(200)}));
        REQUIRE(ins.is_ok());
        REQUIRE(ins.affected_rows() == 2);

        auto res = async_simple::coro::syncAwait(conn->Query(
            "SELECT name, score FROM unit_test_cpp WHERE score > $1 ORDER BY score",
            {gb::DbValue(150)}));
        REQUIRE(res.is_ok());
        REQUIRE(res.rows_count() == 1);
        REQUIRE(res.has_next());
        auto row = res.next();
        REQUIRE(row["name"].as_string() == "bob");
        REQUIRE(row["score"].as_int32() == 200);
        REQUIRE_FALSE(res.has_next());
    }

    SECTION("事务：Begin + Insert + Commit 后可见")
    {
        async_simple::coro::syncAwait(conn->Begin());
        auto ins = async_simple::coro::syncAwait(conn->Query(
            "INSERT INTO unit_test_cpp (name, score) VALUES ($1, $2)",
            {gb::DbValue("tx_cpp"), gb::DbValue(999)}));
        REQUIRE(ins.is_ok());
        REQUIRE(ins.affected_rows() == 1);
        async_simple::coro::syncAwait(conn->Commit());

        REQUIRE(CountRows(*conn) == 1);
        auto res = async_simple::coro::syncAwait(conn->Query(
            "SELECT score FROM unit_test_cpp WHERE name = $1", {gb::DbValue("tx_cpp")}));
        REQUIRE(res.is_ok());
        REQUIRE(res.rows_count() == 1);
        REQUIRE(res.next()["score"].as_int32() == 999);
    }

    SECTION("事务回滚：Begin + Insert + Rollback 后不可见")
    {
        async_simple::coro::syncAwait(conn->Begin());
        auto ins = async_simple::coro::syncAwait(conn->Query(
            "INSERT INTO unit_test_cpp (name, score) VALUES ($1, $2)",
            {gb::DbValue("rb_cpp"), gb::DbValue(111)}));
        REQUIRE(ins.is_ok());
        REQUIRE(ins.affected_rows() == 1);
        async_simple::coro::syncAwait(conn->Rollback());

        REQUIRE(CountRows(*conn) == 0);
    }

    SECTION("Update / Delete 影响行数")
    {
        async_simple::coro::syncAwait(conn->Query(
            "INSERT INTO unit_test_cpp (name, score) VALUES ($1, $2)",
            {gb::DbValue("alice"), gb::DbValue(50)}));

        auto upd = async_simple::coro::syncAwait(conn->Query(
            "UPDATE unit_test_cpp SET score = $1 WHERE name = $2",
            {gb::DbValue(80), gb::DbValue("alice")}));
        REQUIRE(upd.is_ok());
        REQUIRE(upd.affected_rows() == 1);

        auto del = async_simple::coro::syncAwait(conn->Query(
            "DELETE FROM unit_test_cpp WHERE name = $1", {gb::DbValue("alice")}));
        REQUIRE(del.is_ok());
        REQUIRE(del.affected_rows() == 1);
        REQUIRE(CountRows(*conn) == 0);
    }

    SECTION("NULL 值 + FLOAT/DOUBLE/TIMESTAMP 类型映射")
    {
        // 类型映射专用表：REAL(float4) / DOUBLE PRECISION(float8) / TIMESTAMP / 可空列
        async_simple::coro::syncAwait(conn->Execute(
            "CREATE TABLE IF NOT EXISTS unit_test_types ("
            "  id SERIAL PRIMARY KEY,"
            "  f4 REAL,"
            "  f8 DOUBLE PRECISION,"
            "  ts TIMESTAMP,"
            "  note TEXT,"
            "  nullable TEXT"
            ")"));
        async_simple::coro::syncAwait(conn->Execute("DELETE FROM unit_test_types"));

        // 各类型参数写入（含 NULL 参数 DbValue(nullptr)）。
        // ts 用带类型标签的 DbValue(str, TIMESTAMP) 构造 —— 覆盖参数编码层
        // 复杂类型 default 分支（曾把非基础类型参数编码成空串，已修复）。
        auto ins = async_simple::coro::syncAwait(conn->Query(
            "INSERT INTO unit_test_types (f4, f8, ts, note, nullable) VALUES ($1, $2, $3, $4, $5)",
            {gb::DbValue(1.5f), gb::DbValue(2.25),
             gb::DbValue("2024-01-02 03:04:05", gb::DbFieldType::TIMESTAMP),
             gb::DbValue("abc"), gb::DbValue(nullptr)}));
        REQUIRE(ins.is_ok());

        auto res = async_simple::coro::syncAwait(conn->Query(
            "SELECT f4, f8, ts, note, nullable FROM unit_test_types"));
        REQUIRE(res.is_ok());
        REQUIRE(res.rows_count() == 1);
        REQUIRE(res.has_next());
        auto row = res.next();

        // float4 → FLOAT（as_float）
        REQUIRE(row["f4"].type() == gb::DbFieldType::FLOAT);
        REQUIRE(row["f4"].as_float() == 1.5f);
        REQUIRE_FALSE(row["f4"].is_null());

        // float8 → DOUBLE（as_double）
        REQUIRE(row["f8"].type() == gb::DbFieldType::DOUBLE);
        REQUIRE(row["f8"].as_double() == 2.25);

        // timestamp → STRING 兜底（ToDbValue 无专用分支，返回文本格式）
        REQUIRE(row["ts"].type() == gb::DbFieldType::STRING);
        REQUIRE(row["ts"].as_string().find("2024-01-02") != std::string_view::npos);

        // 文本列
        REQUIRE(row["note"].as_string() == "abc");

        // NULL 参数写入 → 读回 NULL_TYPE + is_null()
        REQUIRE(row["nullable"].type() == gb::DbFieldType::NULL_TYPE);
        REQUIRE(row["nullable"].is_null());

        REQUIRE_FALSE(res.has_next());

        async_simple::coro::syncAwait(conn->Execute("DROP TABLE IF EXISTS unit_test_types"));
    }

    CleanTable(*conn);
    async_simple::coro::syncAwait(conn->Close());
    REQUIRE_FALSE(conn->IsConnected());
}

// ── Lua 接口 ─────────────────────────────────────────────────────────

TEST_CASE("PostgreSQL Lua interface", "[pgsql][middleware][lua]")
{
    load_lua_script("pgsql_test.lua");

    run_lua_test("pgsql connect", "test_pg_connect", "pg_state", 10000);
    run_lua_test("pgsql execute", "test_pg_execute", "pg_state", 10000);
    run_lua_test("pgsql transaction", "test_pg_transaction", "pg_state", 10000);
    run_lua_test("pgsql rollback", "test_pg_rollback", "pg_state", 10000);
    run_lua_test("pgsql await", "test_pg_await", "pg_state", 10000);
    run_lua_test("pgsql types", "test_pg_types", "pg_state", 10000);
}
