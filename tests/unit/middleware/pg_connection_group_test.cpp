// ============================================================================
// tests/unit/middleware/pg_connection_group_test.cpp — 连接组门面契约
// 不连真实 PG：只验证连接对象管理、无健康连接时的转发行为与关闭语义。
// ============================================================================
#include "common/test_common.h"

#include "middleware/postgres/db_value.h"
#include "middleware/postgres/pg_connection_group.h"

#include <cstdint>
#include <string>
#include <vector>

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
