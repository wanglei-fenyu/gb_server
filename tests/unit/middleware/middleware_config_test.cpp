#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <vector>
#include <string_view>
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
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <utility>
#include <cmath>
#include <unordered_map>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <condition_variable>
#include <optional>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <cstdint>
#include <type_traits>

import gb.middleware.postgres;
import gb.middleware.redis;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/middleware_config_test.cpp — DB/Redis 配置默认值契约
// ============================================================================


TEST_CASE("middleware config: DbConfig 缺省值与默认端口", "[unit][mwconfig]")
{
    gb::DbConfig c;
    REQUIRE(c.host == "127.0.0.1");
    REQUIRE(c.port == 0); // 0 = 使用默认端口
    REQUIRE(c.user.empty());
    REQUIRE(c.password.empty());
    REQUIRE(c.database.empty());
    REQUIRE(c.schema.empty()); // 环境 schema 缺省为空 = 不注入 search_path
    REQUIRE_FALSE(c.use_ssl);
    REQUIRE(c.connect_timeout_sec == 5);
    REQUIRE(c.query_timeout_sec == 10);
    REQUIRE(c.pool_size == 1); // 缺省单连接 = 旧行为
    REQUIRE(c.min_pool_size == 4);
    REQUIRE(c.max_pool_size == 32);
    REQUIRE(gb::DbConfig::DefaultPort(gb::DbType::POSTGRESQL) == 5432);
    static_assert(std::is_same_v<std::underlying_type_t<gb::DbType>, uint8_t>);
}

TEST_CASE("middleware config: BuildPgConnString 契约与 schema 环境隔离", "[unit][mwconfig]")
{
    gb::DbConfig c;
    c.host     = "192.168.1.10";
    c.user     = "gb";
    c.password = "secret";
    c.database = "game";

    // 缺省：端口取默认 5432，sslmode=disable，不带 options
    const std::string base = gb::BuildPgConnString(c);
    REQUIRE(base.find("host=192.168.1.10") != std::string::npos);
    REQUIRE(base.find("port=5432") != std::string::npos);
    REQUIRE(base.find("user=gb") != std::string::npos);
    REQUIRE(base.find("password=secret") != std::string::npos);
    REQUIRE(base.find("dbname=game") != std::string::npos);
    REQUIRE(base.find("connect_timeout=5") != std::string::npos);
    REQUIRE(base.find("sslmode=disable") != std::string::npos);
    REQUIRE(base.find("options=") == std::string::npos);

    // 非空 schema → options=-csearch_path=<schema>（裸表名 SQL 落到该 schema）
    c.schema = "dev";
    std::string with_schema = gb::BuildPgConnString(c);
    REQUIRE(with_schema.find("options=-csearch_path=dev") != std::string::npos);
    REQUIRE(with_schema.find(base) != std::string::npos); // 其余字段不变
    c.schema = "prod_2";
    REQUIRE(gb::BuildPgConnString(c).find("options=-csearch_path=prod_2") !=
            std::string::npos);

    // 端口显式指定 / ssl / timeout 覆盖
    c.port               = 6543;
    c.use_ssl            = true;
    c.connect_timeout_sec = 9;
    const std::string custom = gb::BuildPgConnString(c);
    REQUIRE(custom.find("port=6543") != std::string::npos);
    REQUIRE(custom.find("port=5432") == std::string::npos);
    REQUIRE(custom.find("sslmode=require") != std::string::npos);
    REQUIRE(custom.find("connect_timeout=9") != std::string::npos);
    REQUIRE(custom.find("sslmode=disable") == std::string::npos);
}

TEST_CASE("middleware config: RedisConfig 缺省值", "[unit][mwconfig]")
{
    RedisConfig c;
    REQUIRE(c.host == "127.0.0.1");
    REQUIRE(c.port == 6379);
    REQUIRE(c.password.empty());
    REQUIRE(c.db_index == 0);
    REQUIRE(c.pool_size == 4);
    REQUIRE(c.timeout_ms == 5000);
}
