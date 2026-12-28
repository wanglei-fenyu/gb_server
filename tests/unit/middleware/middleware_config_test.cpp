// ============================================================================
// tests/unit/middleware/middleware_config_test.cpp — DB/Redis 配置默认值契约
// ============================================================================
#include "common/test_common.h"

#include "middleware/postgres/db_config.h"
#include "middleware/redis/redis_config.h"

TEST_CASE("middleware config: DbConfig 缺省值与默认端口", "[unit][mwconfig]")
{
    gb::DbConfig c;
    REQUIRE(c.host == "127.0.0.1");
    REQUIRE(c.port == 0); // 0 = 使用默认端口
    REQUIRE(c.user.empty());
    REQUIRE(c.password.empty());
    REQUIRE(c.database.empty());
    REQUIRE_FALSE(c.use_ssl);
    REQUIRE(c.connect_timeout_sec == 5);
    REQUIRE(c.query_timeout_sec == 10);
    REQUIRE(c.min_pool_size == 4);
    REQUIRE(c.max_pool_size == 32);
    REQUIRE(gb::DbConfig::DefaultPort(gb::DbType::POSTGRESQL) == 5432);
    static_assert(std::is_same_v<std::underlying_type_t<gb::DbType>, uint8_t>);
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
