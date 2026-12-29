#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <memory>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <queue>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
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
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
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
#include <string>
#include <vector>
#include <string_view>
#include <utility>
#include <cstdint>
#include <stdexcept>

import gb.middleware.postgres;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/db_result_test.cpp — DbResult/DbRow/DbField 结果集契约
// ============================================================================



namespace
{
gb::DbField Field(std::string name, gb::DbValue v)
{
    return gb::DbField(std::move(name), std::move(v));
}
}

TEST_CASE("db_result: DbField 名称/类型/取值转发", "[unit][dbresult]")
{
    gb::DbField f = Field("age", gb::DbValue(int32_t{18}));
    REQUIRE(f.name() == "age");
    REQUIRE(f.type() == gb::DbFieldType::INT32);
    REQUIRE_FALSE(f.is_null());
    REQUIRE(f.as_int32() == 18);
    REQUIRE(f.value().type() == gb::DbFieldType::INT32);

    gb::DbField nil = Field("nothing", gb::DbValue(nullptr));
    REQUIRE(nil.is_null());
    REQUIRE(nil.name() == "nothing");

    gb::DbField s = Field("name", gb::DbValue(std::string("alice")));
    REQUIRE(s.as_string() == "alice");
    REQUIRE(s.type() == gb::DbFieldType::STRING);
}

TEST_CASE("db_result: DbRow 下标访问与未知名返回空字段", "[unit][dbresult]")
{
    std::vector<gb::DbField> fs;
    fs.push_back(Field("id", gb::DbValue(int64_t{7})));
    fs.push_back(Field("name", gb::DbValue(std::string("bob"))));
    gb::DbRow row(std::move(fs));

    REQUIRE(row.field_count() == 2);
    REQUIRE(row[0].name() == "id");
    REQUIRE(row[0].as_int64() == 7);
    REQUIRE(row[1].as_string() == "bob");
    REQUIRE(row[std::string_view("name")].as_string() == "bob");
    REQUIRE(row[std::string_view("missing")].name().empty());
    REQUIRE(row[std::string_view("missing")].is_null());
    REQUIRE_THROWS_AS(row[99], std::out_of_range);
}

TEST_CASE("db_result: Rows 迭代与列数", "[unit][dbresult]")
{
    std::vector<gb::DbRow> rows;
    rows.emplace_back(std::vector<gb::DbField>{Field("a", gb::DbValue(int32_t{1}))});
    rows.emplace_back(std::vector<gb::DbField>{Field("a", gb::DbValue(int32_t{2}))});
    auto r = gb::DbResult::Rows(std::move(rows), 1);

    REQUIRE(r.is_ok());
    REQUIRE_FALSE(r.is_error());
    REQUIRE(r.rows_count() == 2);
    REQUIRE(r.column_count() == 1);
    REQUIRE(r.affected_rows() == 0);

    REQUIRE(r.has_next());
    REQUIRE(r.next()[0].as_int32() == 1);
    REQUIRE(r.has_next());
    REQUIRE(r.next()[0].as_int32() == 2);
    REQUIRE_FALSE(r.has_next());
    REQUIRE(r.next().field_count() == 0); // 越界返回空行，不崩溃
    REQUIRE_FALSE(r.has_next());
}

TEST_CASE("db_result: AffectedRows 与 Error 模式", "[unit][dbresult]")
{
    auto a = gb::DbResult::AffectedRows(5, 99);
    REQUIRE(a.is_ok());
    REQUIRE(a.affected_rows() == 5);
    REQUIRE(a.insert_id() == 99);
    REQUIRE(a.rows_count() == 0);
    REQUIRE_FALSE(a.has_next());

    auto b = gb::DbResult::AffectedRows(0);
    REQUIRE(b.insert_id() == 0);

    auto e = gb::DbResult::Error("connection lost", 42);
    REQUIRE(e.is_error());
    REQUIRE_FALSE(e.is_ok());
    REQUIRE(e.error().code == 42);
    REQUIRE(e.error().message == "connection lost");
    REQUIRE(e.rows_count() == 0);

    auto e2 = gb::DbResult::Error("bad");
    REQUIRE(e2.error().code == -1);

    gb::DbResult empty;
    REQUIRE(empty.is_error());
    REQUIRE(empty.error().code == 0);
    REQUIRE(empty.error().message.empty());
}
