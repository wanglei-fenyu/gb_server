#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <utility>
#include <set>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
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
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <cstddef>

import gb.server.db.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/pg_catalog_test.cpp — SQL 目录契约（纯逻辑，不连 PG）
// 覆盖：标识符白名单、migration 文件名解析、目录扫描、版本排序与连续性校验。
// ============================================================================



namespace fs = std::filesystem;
using gb::db::PgCatalog;
using gb::db::SqlDatabase;
using gb::db::SqlMigration;

namespace
{

struct TempSqlRoot
{
    fs::path root;

    TempSqlRoot()
        : root(fs::temp_directory_path() / "gb_pg_catalog_test")
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root);
    }
    ~TempSqlRoot()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void Put(const std::string& rel, const std::string& content = "-- sql\n")
    {
        fs::path p = root / rel;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary);
        out << content;
    }
};

} // namespace

TEST_CASE("pg_catalog: 标识符白名单", "[unit][db][pg_catalog]")
{
    CHECK(PgCatalog::IsValidIdentifier("user"));
    CHECK(PgCatalog::IsValidIdentifier("game"));
    CHECK(PgCatalog::IsValidIdentifier("order"));
    CHECK(PgCatalog::IsValidIdentifier("dev"));
    CHECK(PgCatalog::IsValidIdentifier("prod_2"));
    CHECK(PgCatalog::IsValidIdentifier("_private"));

    CHECK_FALSE(PgCatalog::IsValidIdentifier(""));
    CHECK_FALSE(PgCatalog::IsValidIdentifier("User"));       // 大写
    CHECK_FALSE(PgCatalog::IsValidIdentifier("2game"));      // 数字开头
    CHECK_FALSE(PgCatalog::IsValidIdentifier("game-order")); // 连字符
    CHECK_FALSE(PgCatalog::IsValidIdentifier("dev;DROP"));   // 注入
    CHECK_FALSE(PgCatalog::IsValidIdentifier("a b"));
    CHECK_FALSE(PgCatalog::IsValidIdentifier(std::string(64, 'a'))); // PG 上限 63
    CHECK(PgCatalog::IsValidIdentifier(std::string(63, 'a')));
}

TEST_CASE("pg_catalog: migration 文件名解析", "[unit][db][pg_catalog]")
{
    SqlMigration mig;
    std::string  err;
    REQUIRE(PgCatalog::ParseMigrationFile("V001__init.sql", mig, err));
    CHECK(mig.version == 1);
    CHECK(mig.filename == "V001__init.sql");
    CHECK(mig.description == "init");
    CHECK(mig.path.empty()); // path 由 Load 填

    REQUIRE(PgCatalog::ParseMigrationFile("V12__add_level_2.sql", mig, err));
    CHECK(mig.version == 12);
    CHECK(mig.description == "add_level_2");

    CHECK_FALSE(PgCatalog::ParseMigrationFile("init.sql", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("V0__zero.sql", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("Vx__bad.sql", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("V1__.sql", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("V1__no_suffix.txt", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("V1__bad-name.sql", mig, err));
    CHECK_FALSE(PgCatalog::ParseMigrationFile("V1000000__too_big.sql", mig, err));
}

TEST_CASE("pg_catalog: 扫描目录得到按名排序的库与按版本排序的迁移", "[unit][db][pg_catalog]")
{
    TempSqlRoot tmp;
    tmp.Put("user/V001__init.sql");
    tmp.Put("user/V002__add_level.sql");
    tmp.Put("user/README.md", "not sql");
    tmp.Put("game/V001__init.sql");
    tmp.Put("order/V001__init.sql");

    std::vector<SqlDatabase> dbs;
    std::string              err;
    REQUIRE(PgCatalog::Load(tmp.root.string(), dbs, err));
    REQUIRE(dbs.size() == 3);
    CHECK(dbs[0].name == "game");
    CHECK(dbs[1].name == "order");
    CHECK(dbs[2].name == "user");
    CHECK(fs::is_directory(dbs[2].dir));
    CHECK(dbs[2].dir == (tmp.root / "user").string());
    REQUIRE(dbs[2].migrations.size() == 2); // README.md 被忽略
    CHECK(dbs[2].migrations[0].version == 1);
    CHECK(dbs[2].migrations[1].version == 2);
    CHECK(dbs[2].migrations[0].description == "init");
    CHECK(dbs[2].migrations[1].description == "add_level");
    CHECK_FALSE(dbs[2].migrations[0].path.empty());
    CHECK(fs::exists(dbs[2].migrations[0].path));
}

TEST_CASE("pg_catalog: 版本号不连续/重复、目录名非法、空目录均拒绝", "[unit][db][pg_catalog]")
{
    std::vector<SqlDatabase> dbs;
    std::string              err;
    {
        TempSqlRoot tmp;
        tmp.Put("user/V001__init.sql");
        tmp.Put("user/V003__jump.sql");
        CHECK_FALSE(PgCatalog::Load(tmp.root.string(), dbs, err));
        CHECK(err.find("不连续或重复") != std::string::npos);
    }
    {
        TempSqlRoot tmp;
        tmp.Put("user/V1__a.sql");
        tmp.Put("user/V1__b.sql"); // 同版本号不同描述
        CHECK_FALSE(PgCatalog::Load(tmp.root.string(), dbs, err));
        CHECK(err.find("不连续或重复") != std::string::npos);
    }
    {
        TempSqlRoot tmp;
        tmp.Put("User/V001__init.sql"); // 大写目录名
        CHECK_FALSE(PgCatalog::Load(tmp.root.string(), dbs, err));
        CHECK(err.find("库目录名非法") != std::string::npos);
    }
    {
        TempSqlRoot tmp;
        tmp.Put("user/README.md"); // 有库目录但无 SQL
        CHECK_FALSE(PgCatalog::Load(tmp.root.string(), dbs, err));
        CHECK(err.find("没有任何") != std::string::npos);
    }
    {
        TempSqlRoot tmp;
        CHECK_FALSE(PgCatalog::Load(tmp.root.string(), dbs, err));
        CHECK(err.find("没有库目录") != std::string::npos);
    }
    {
        CHECK_FALSE(PgCatalog::Load((fs::temp_directory_path() / "gb_no_such_pg_root").string(),
                                    dbs, err));
        CHECK(err.find("不存在") != std::string::npos);
    }
}

TEST_CASE("pg_catalog: migration 版本表契约", "[unit][db][pg_catalog]")
{
    CHECK(std::string(PgCatalog::kMigrationTable) == "schema_migrations");
    CHECK(PgCatalog::IsValidIdentifier(PgCatalog::kMigrationTable));
}

TEST_CASE("pg_catalog: 真实 resource/sql 目录符合启动契约", "[unit][db][pg_catalog]")
{
    // 守护线上 SQL 目录：db_server 启动时直接 Load 这个目录，
    // 目录名 / 文件名 / 版本连续性写歪会让服务起不来，这里提前拦住。
    const auto root = testutil::ProjectRoot() / "resource" / "sql";
    REQUIRE(fs::exists(root));

    std::vector<SqlDatabase> dbs;
    std::string              err;
    REQUIRE(PgCatalog::Load(root.string(), dbs, err));
    REQUIRE(dbs.size() >= 3);

    auto find_db = [&dbs](const std::string& name) -> const SqlDatabase* {
        for (const auto& db : dbs)
            if (db.name == name) return &db;
        return nullptr;
    };
    for (const char* required : {"user", "game", "order"})
    {
        const SqlDatabase* db = find_db(required);
        REQUIRE(db != nullptr);
        CHECK(PgCatalog::IsValidIdentifier(db->name));
        CHECK(fs::is_directory(db->dir));
        REQUIRE_FALSE(db->migrations.empty());
        for (size_t i = 0; i < db->migrations.size(); ++i)
        {
            const SqlMigration& mig = db->migrations[i];
            CHECK(mig.version == i + 1); // 从 1 连续
            CHECK(mig.filename.rfind("V", 0) == 0);
            CHECK(mig.filename.size() > 4);
            CHECK(mig.filename.substr(mig.filename.size() - 4) == ".sql");
            CHECK_FALSE(mig.description.empty());
            REQUIRE(fs::exists(mig.path));
            CHECK(fs::file_size(mig.path) > 0); // SQL 文件不能是空的
        }
    }

    // game 库已有第二个版本文件：验证"改表结构 = 加一个 V00N__*.sql"的模型真实生效。
    const SqlDatabase* game = find_db("game");
    REQUIRE(game->migrations.size() >= 2);
    CHECK(game->migrations[1].version == 2);
}
