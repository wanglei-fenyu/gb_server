#include "gb_base_prelude.h"
import gb.middleware.postgres;

// ============================================================================
// tests/unit/middleware/db_value_test.cpp — DbValue 构造 / 访问 / 类型名测试
// ============================================================================
#include "common/test_common.h"


#include <string>
#include <type_traits>

using namespace testutil;

TEST_CASE("db_value: 各类型构造与读取", "[unit][db]")
{
    REQUIRE(gb::DbValue().is_null());
    REQUIRE(gb::DbValue(nullptr).is_null());

    REQUIRE(gb::DbValue(true).type() == gb::DbFieldType::BOOL);
    REQUIRE(gb::DbValue(true).as_bool() == true);

    REQUIRE(gb::DbValue(static_cast<int8_t>(-8)).as_int8() == -8);
    REQUIRE(gb::DbValue(static_cast<int16_t>(-1600)).as_int16() == -1600);
    REQUIRE(gb::DbValue(static_cast<int32_t>(-320000)).as_int32() == -320000);
    REQUIRE(gb::DbValue(static_cast<int64_t>(-6400000000LL)).as_int64() == -6400000000LL);
    REQUIRE(gb::DbValue(static_cast<uint64_t>(18446744073709551615ULL)).as_uint64()
            == 18446744073709551615ULL);

    REQUIRE(gb::DbValue(1.5f).as_float() == 1.5f);
    REQUIRE(gb::DbValue(2.25).as_double() == 2.25);

    REQUIRE(gb::DbValue(std::string("text")).as_string() == "text");
    REQUIRE(gb::DbValue("cstr").as_string() == "cstr");
    REQUIRE(gb::DbValue(std::string_view("view")).as_string() == "view");

    // 复杂 PG 类型：值在 str_val_，但 type() 保留指定类型
    gb::DbValue uuid(std::string("550e8400-e29b-41d4-a716-446655440000"), gb::DbFieldType::UUID);
    REQUIRE(uuid.type() == gb::DbFieldType::UUID);
    REQUIRE_FALSE(uuid.is_null());
    REQUIRE(uuid.as_string() == "550e8400-e29b-41d4-a716-446655440000");
}

TEST_CASE("db_value: DbFieldTypeName 覆盖全部枚举且无 UNKNOWN", "[unit][db]")
{
    const gb::DbFieldType types[] = {
        gb::DbFieldType::NULL_TYPE, gb::DbFieldType::BOOL,
        gb::DbFieldType::INT8, gb::DbFieldType::INT16, gb::DbFieldType::INT32,
        gb::DbFieldType::INT64, gb::DbFieldType::UINT64,
        gb::DbFieldType::FLOAT, gb::DbFieldType::DOUBLE, gb::DbFieldType::NUMERIC,
        gb::DbFieldType::STRING, gb::DbFieldType::BLOB,
        gb::DbFieldType::DATE, gb::DbFieldType::TIME,
        gb::DbFieldType::TIMESTAMP, gb::DbFieldType::TIMESTAMPTZ,
        gb::DbFieldType::INTERVAL, gb::DbFieldType::UUID,
        gb::DbFieldType::JSON, gb::DbFieldType::INET, gb::DbFieldType::MACADDR,
        gb::DbFieldType::GEOMETRY, gb::DbFieldType::TSVECTOR, gb::DbFieldType::RANGE,
        gb::DbFieldType::PG_LSN, gb::DbFieldType::XML, gb::DbFieldType::ARRAY,
        gb::DbFieldType::MONEY, gb::DbFieldType::BIT,
    };

    for (auto t : types)
    {
        const char* name = gb::DbFieldTypeName(t);
        REQUIRE(name != nullptr);
        REQUIRE(std::string(name) != "UNKNOWN");
        REQUIRE(std::string(name).size() > 0);
    }

    // 越界枚举值安全回退为 UNKNOWN
    REQUIRE(std::string(gb::DbFieldTypeName(static_cast<gb::DbFieldType>(250))) == "UNKNOWN");
}
