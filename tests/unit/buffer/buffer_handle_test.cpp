#include "gb_base_prelude.h"
import gb.base.buffer;

// ============================================================================
// tests/unit/buffer/buffer_handle_test.cpp — BufferHandle 联合字段布局
// ============================================================================
#include "common/test_common.h"


#include <cstring>

TEST_CASE("buffer_handle: WriteBuffer 构造初始化 capacity", "[unit][bufhandle]")
{
    char raw[64]{};
    gb::BufferHandle h(raw, 64);
    REQUIRE(h.data == raw);
    REQUIRE(h.size == 0);
    REQUIRE(h.capacity == 64);
    REQUIRE(h.offset == 64); // union 同一存储
}

TEST_CASE("buffer_handle: ReadBuffer 构造初始化 size/offset", "[unit][bufhandle]")
{
    char raw[32]{};
    std::memcpy(raw, "hello", 5);
    gb::BufferHandle h(raw, 5, 2);
    REQUIRE(h.data == raw);
    REQUIRE(h.size == 5);
    REQUIRE(h.offset == 2);
    REQUIRE(h.capacity == 2); // union 同一存储
    REQUIRE(h.data[h.offset] == 'l');
}

TEST_CASE("buffer_handle: 写入 union 成员会改变另一成员", "[unit][bufhandle]")
{
    char raw[8]{};
    gb::BufferHandle h(raw, 8);
    h.offset = 3;
    REQUIRE(h.capacity == 3);
    h.capacity = 7;
    REQUIRE(h.offset == 7);
}
