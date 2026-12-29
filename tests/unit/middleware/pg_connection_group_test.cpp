#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <string_view>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <functional>
#include <queue>
#include <cstddef>
#include <string.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <climits>
#include <map>
#include <iostream>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <condition_variable>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <string>
#include <thread>
#include <vector>
#include <memory>

import gb.middleware.postgres;
import gb.net.base;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/pg_connection_group_test.cpp — 连接组门面契约
// 不连真实 PG：只验证连接对象管理、无健康连接时的转发行为与关闭语义。
// ============================================================================



TEST_CASE("pg connection group: Init 与连接对象契约", "[unit][pggroup]")
{
    Asio::io_context io;
    auto group = std::make_shared<gb::PgConnectionGroup>(io);

    REQUIRE(group->Size() == 0);
    REQUIRE_FALSE(group->Primary());
    REQUIRE(group->HealthyCount() == 0);
    REQUIRE_FALSE(group->Acquire());

    group->Init(4);
    REQUIRE(group->Size() == 4);
    REQUIRE(group->HealthyCount() == 0); // 只建对象，未发起连接
    auto primary = group->Primary();
    REQUIRE(primary);
    REQUIRE(group->Primary() == primary); // 启动期 DDL 固定的那条
    REQUIRE_FALSE(group->Acquire());      // 无健康连接

    group->Init(0); // n<1 按 1 处理，保证至少有主连接
    REQUIRE(group->Size() == 1);
    REQUIRE(group->Primary());
    group->Init(2); // 可重新初始化
    REQUIRE(group->Size() == 2);
}

TEST_CASE("pg connection group: 无健康连接时异步 API 返回错误结果", "[unit][pggroup]")
{
    Asio::io_context io;
    auto group = std::make_shared<gb::PgConnectionGroup>(io);
    group->Init(3);

    int calls = 0;
    std::string msg;
    group->AsyncQuery("SELECT 1", [&](gb::DbResult r) {
        ++calls;
        REQUIRE(r.is_error());
        msg = r.error().message;
    });
    std::vector<gb::DbValue> params{gb::DbValue(static_cast<int64_t>(1))};
    int param_calls = 0;
    group->AsyncQuery("SELECT $1", params, [&](gb::DbResult r) {
        ++param_calls;
        REQUIRE(r.is_error());
    });
    int exec_calls = 0;
    uint64_t affected = 99;
    group->AsyncExecute("DELETE FROM t", [&](uint64_t n) {
        ++exec_calls;
        affected = n;
    });

    io.run();
    REQUIRE(calls == 1);
    REQUIRE(msg.find("no healthy pg connection") != std::string::npos);
    REQUIRE(param_calls == 1);
    REQUIRE(exec_calls == 1);
    REQUIRE(affected == 0);
}

TEST_CASE("pg connection group: AsyncClose 全部完成才回调", "[unit][pggroup]")
{
    Asio::io_context io;
    auto group = std::make_shared<gb::PgConnectionGroup>(io);
    group->Init(3);
    int closes = 0;
    group->AsyncClose([&]() { ++closes; });
    io.run();
    REQUIRE(closes == 1);

    Asio::io_context io2;
    auto empty = std::make_shared<gb::PgConnectionGroup>(io2);
    int empty_closes = 0;
    empty->AsyncClose([&]() { ++empty_closes; });
    REQUIRE(empty_closes == 1); // 空组直接回调
}

TEST_CASE("pg connection group: 同步 API 无健康连接/未连接/IO 线程返回错误", "[unit][pggroup]")
{
    Asio::io_context io;
    auto group = std::make_shared<gb::PgConnectionGroup>(io);
    group->Init(2);

    auto r1 = group->QuerySync("SELECT 1");
    REQUIRE(r1.is_error());
    CHECK(r1.error().message.find("no healthy pg connection") != std::string::npos);

    std::vector<gb::DbValue> params{gb::DbValue(static_cast<int64_t>(1))};
    auto r2 = group->QuerySync("SELECT $1", params);
    REQUIRE(r2.is_error());
    CHECK(r2.error().message.find("no healthy pg connection") != std::string::npos);

    auto r3 = group->ExecuteSync("DELETE FROM t");
    REQUIRE(r3.is_error());
    CHECK(r3.error().message.find("no healthy pg connection") != std::string::npos);

    // 单连接未连接时直接返回 not connected，不阻塞
    Asio::io_context io2;
    auto conn = std::make_shared<gb::PgConnection>(io2);
    auto cr = conn->QuerySync("SELECT 1");
    REQUIRE(cr.is_error());
    CHECK(cr.error().message.find("not connected") != std::string::npos);
    auto crp = conn->QuerySync("SELECT $1", params);
    REQUIRE(crp.is_error());
    CHECK(crp.error().message.find("not connected") != std::string::npos);
    CHECK_FALSE(conn->BeginSync());
    CHECK_FALSE(conn->CommitSync());
    CHECK_FALSE(conn->RollbackSync());

    // 在所属 IO 线程上调用同步 API：直接返回错误，不会死锁
    std::string io_err;
    Asio::post(io, [&]() {
        auto r = group->QuerySync("SELECT 1");
        io_err = r.error().message;
    });
    io.run();
    CHECK(io_err.find("io thread") != std::string::npos);
}

TEST_CASE("pg connection group: 同步接口实连读写（设置 GB_TEST_PG_HOST 时运行）", "[unit][pggroup]")
{
    const char* host = std::getenv("GB_TEST_PG_HOST");
    if (!host || !*host)
    {
        WARN("GB_TEST_PG_HOST 未设置，跳过 PG 同步接口实连测试");
        return;
    }

    gb::DbConfig cfg;
    cfg.host = host;
    if (const char* v = std::getenv("GB_TEST_PG_PORT"); v && *v)
        cfg.port = static_cast<uint16_t>(std::stoi(v));
    if (const char* v = std::getenv("GB_TEST_PG_USER"))
        cfg.user = v;
    if (const char* v = std::getenv("GB_TEST_PG_PASSWORD"))
        cfg.password = v;
    if (const char* v = std::getenv("GB_TEST_PG_DATABASE"); v && *v)
        cfg.database = v;

    Asio::io_context io;
    auto             guard = Asio::make_work_guard(io);
    std::thread      io_thread([&io]() { io.run(); });

    {
        auto group = std::make_shared<gb::PgConnectionGroup>(io);
        group->Init(1);
        REQUIRE(group->ConnectPrimarySync(cfg));
        REQUIRE(group->Primary()->IsConnected());

        auto one = group->QuerySync("SELECT 1 AS v");
        REQUIRE(one.is_ok());
        REQUIRE(one.rows_count() == 1);
        CHECK(one.next()["v"].as_int64() == 1);

        std::vector<gb::DbValue> params{gb::DbValue(static_cast<int64_t>(42)),
                                        gb::DbValue(std::string("hi"))};
        auto two = group->QuerySync("SELECT $1::int AS n, $2::text AS s", params);
        REQUIRE(two.is_ok());
        REQUIRE(two.rows_count() == 1);
        auto row = two.next();
        CHECK(row["n"].as_int64() == 42);
        CHECK(row["s"].as_string() == "hi");

        auto create = group->ExecuteSync(
            "CREATE TEMP TABLE gb_sync_test(id int primary key, v text)");
        REQUIRE(create.is_ok());
        auto ins = group->ExecuteSync(
            "INSERT INTO gb_sync_test VALUES (1, 'a'), (2, 'b')");
        REQUIRE(ins.is_ok());
        CHECK(ins.affected_rows() == 2);

        // 事务：BEGIN / INSERT / COMMIT
        auto conn = group->Primary();
        REQUIRE(conn->BeginSync());
        auto ins2 = conn->ExecuteSync("INSERT INTO gb_sync_test VALUES (3, 'c')");
        REQUIRE(ins2.is_ok());
        REQUIRE(conn->CommitSync());
        auto cnt = group->QuerySync("SELECT count(*) AS c FROM gb_sync_test");
        REQUIRE(cnt.is_ok());
        REQUIRE(cnt.rows_count() == 1);
        CHECK(cnt.next()["c"].as_int64() == 3);

        // 事务：BEGIN / DELETE / ROLLBACK（回滚后仍为 3 行）
        REQUIRE(conn->BeginSync());
        auto del = conn->ExecuteSync("DELETE FROM gb_sync_test");
        REQUIRE(del.is_ok());
        CHECK(del.affected_rows() == 3);
        REQUIRE(conn->RollbackSync());
        auto cnt2 = group->QuerySync("SELECT count(*) AS c FROM gb_sync_test");
        REQUIRE(cnt2.is_ok());
        CHECK(cnt2.next()["c"].as_int64() == 3);

        // SQL 错误保留 error 信息
        auto bad = group->QuerySync("SELECT * FROM gb_no_such_table_sync");
        CHECK(bad.is_error());
        CHECK_FALSE(bad.error().message.empty());

        // 关闭连接组
        std::promise<void> closed;
        auto closed_fut = closed.get_future();
        group->AsyncClose([&closed]() { closed.set_value(); });
        REQUIRE(closed_fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    }

    guard.reset();
    io.stop();
    io_thread.join();
}
