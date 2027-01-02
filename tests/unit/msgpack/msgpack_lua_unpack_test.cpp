#include <sol/sol.hpp>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <system_error>
#include <vector>
#include <catch2/catch_test_macros.hpp>

import gb.base.msgpack;

// tests/unit/msgpack/msgpack_lua_unpack_test.cpp — Lua 栈解包（msgpack.unpack）健壮性回归
// 覆盖：非法/保留标签、截断容器、非法 map key、部分成功时的返回个数与栈深度、
// 调用方已有栈内容时只统计本次解出的值，以及合法嵌套/16/32 位容器解码。

namespace
{
std::vector<uint8_t> Bytes(std::initializer_list<int> bytes)
{
    auto out = std::vector<uint8_t>{};
    out.reserve(bytes.size());
    for (const int b : bytes)
        out.push_back(static_cast<uint8_t>(b));
    return out;
}

// Packer 的 float64 按主机字节序写出，这里沿用同一约定构造 NaN key。
std::vector<uint8_t> MapWithDoubleKey(const double key)
{
    auto out = std::vector<uint8_t>{0x81, 0xcb};
    const auto* raw = reinterpret_cast<const uint8_t*>(&key);
    out.insert(out.end(), raw, raw + sizeof(double));
    out.push_back(0x01);
    return out;
}

sol::table DecodeTable(sol::state& lua, const std::vector<uint8_t>& data)
{
    const int base = lua_gettop(lua.lua_state());
    std::error_code ec;
    auto values = gb::msgpack::unpack(lua, data, ec);
    REQUIRE_FALSE(ec);
    REQUIRE(values.size() == 1);
    auto table = values.get<sol::table>(0);
    lua_settop(lua.lua_state(), base);
    return table;
}

struct MalformedCase
{
    const char* name;
    std::vector<uint8_t> data;
};
} // namespace

TEST_CASE("msgpack-lua: 非法标签/截断容器返回错误且不破坏 Lua 栈", "[unit][msgpack][lua][malformed]")
{
    sol::state lua;
    const std::vector<MalformedCase> cases = {
        {"fixmap 非法 key 标签", Bytes({0x81, 0xc1, 0x01})},
        {"fixmap 非法 value 标签", Bytes({0x81, 0x01, 0xc1})},
        {"fixmap nil key", Bytes({0x81, 0xc0, 0x01})},
        {"fixmap NaN key", MapWithDoubleKey(std::numeric_limits<double>::quiet_NaN())},
        {"fixarray 非法元素", Bytes({0x91, 0xc1})},
        {"array16 非法元素", Bytes({0xdc, 0x00, 0x01, 0xc1})},
        {"array32 非法元素", Bytes({0xdd, 0x00, 0x00, 0x00, 0x01, 0xc1})},
        {"map16 非法 key", Bytes({0xde, 0x00, 0x01, 0xc1, 0x01})},
        {"map16 非法 value", Bytes({0xde, 0x00, 0x01, 0x01, 0xc1})},
        {"map32 非法 key", Bytes({0xdf, 0x00, 0x00, 0x00, 0x01, 0xc1, 0x01})},
        {"map32 非法 value", Bytes({0xdf, 0x00, 0x00, 0x00, 0x01, 0x01, 0xc1})},
        {"table 非法 key", Bytes({0xe0, 0x00, 0x00, 0x00, 0x01, 0xc1, 0x01})},
        {"fixarray 截断", Bytes({0x92, 0x01})},
        {"fixarray 字符串元素截断", Bytes({0x91, 0xa5, 0x68, 0x69})},
        {"fixmap 截断", Bytes({0x82, 0xa1, 0x61, 0x01})},
        {"array16 截断", Bytes({0xdc, 0x00, 0x02, 0x01})},
        {"array32 截断", Bytes({0xdd, 0x00, 0x00, 0x00, 0x02, 0x01})},
        {"map16 截断", Bytes({0xde, 0x00, 0x02, 0xa1, 0x61, 0x01})},
        {"map32 截断", Bytes({0xdf, 0x00, 0x00, 0x00, 0x02, 0xa1, 0x61, 0x01})},
        {"array16 长度头截断", Bytes({0xdc, 0x00})},
        {"map16 长度头截断", Bytes({0xde, 0x00})},
        {"保留标签 0xc1", Bytes({0xc1})},
        {"ext8 未支持", Bytes({0xc7, 0x00})},
        {"fixext1 未支持", Bytes({0xd4, 0x00})},
    };

    for (const auto& item : cases)
    {
        INFO("case: " << item.name);
        const int top_before = lua_gettop(lua.lua_state());
        std::error_code ec;
        auto values = gb::msgpack::unpack(lua, item.data, ec);
        REQUIRE(static_cast<bool>(ec));
        REQUIRE(values.size() == 0);
        REQUIRE(lua_gettop(lua.lua_state()) == top_before);
    }
}

TEST_CASE("msgpack-lua: 出错时只统计本次完整解出的顶层值", "[unit][msgpack][lua][malformed]")
{
    sol::state lua;
    // 模拟从 Lua 绑定进入时栈上还留着调用方参数；旧实现会把它们算成解包结果。
    lua_pushinteger(lua.lua_state(), 111);
    lua_pushinteger(lua.lua_state(), 222);
    const int base = lua_gettop(lua.lua_state());

    SECTION("首个值就失败")
    {
        std::error_code ec;
        auto values = gb::msgpack::unpack(lua, Bytes({0x91, 0xc1}), ec);
        REQUIRE(static_cast<bool>(ec));
        REQUIRE(values.size() == 0);
        REQUIRE(lua_gettop(lua.lua_state()) == base);
    }

    SECTION("第二个值失败时保留第一个值")
    {
        std::error_code ec;
        auto values = gb::msgpack::unpack(lua, Bytes({0x01, 0x91, 0xc1}), ec);
        REQUIRE(static_cast<bool>(ec));
        REQUIRE(values.size() == 1);
        REQUIRE(values.get<int>(0) == 1);
        REQUIRE(lua_gettop(lua.lua_state()) == base + 1);
    }

    SECTION("全部合法时保持参数顺序")
    {
        std::error_code ec;
        auto values = gb::msgpack::unpack(lua, Bytes({0x01, 0xa1, 0x78, 0x93, 0x02, 0x03, 0x04}), ec);
        REQUIRE_FALSE(ec);
        REQUIRE(values.size() == 3);
        REQUIRE(values.get<int>(0) == 1);
        REQUIRE(values.get<std::string>(1) == "x");
        sol::table arr = values.get<sol::table>(2);
        REQUIRE(arr.size() == 3);
        REQUIRE(arr.get<int>(1) == 2);
        REQUIRE(lua_gettop(lua.lua_state()) == base + 3);
    }
}

TEST_CASE("msgpack-lua: 合法嵌套 map/array 正常解码", "[unit][msgpack][lua]")
{
    sol::state lua;

    // {"list":[1,2,{"k":"v"}],"meta":{"count":2,"flag":false}}
    const auto data = Bytes({
        0x82,
        0xa4, 0x6c, 0x69, 0x73, 0x74, 0x93, 0x01, 0x02, 0x81, 0xa1, 0x6b, 0xa1, 0x76,
        0xa4, 0x6d, 0x65, 0x74, 0x61, 0x82,
        0xa5, 0x63, 0x6f, 0x75, 0x6e, 0x74, 0x02,
        0xa4, 0x66, 0x6c, 0x61, 0x67, 0xc2,
    });

    const int base = lua_gettop(lua.lua_state());
    std::error_code ec;
    auto values = gb::msgpack::unpack(lua, data, ec);
    REQUIRE_FALSE(ec);
    REQUIRE(values.size() == 1);
    REQUIRE(lua_gettop(lua.lua_state()) == base + 1);

    const sol::table root = values.get<sol::table>(0);
    const sol::table list = root.get<sol::table>("list");
    REQUIRE(list.size() == 3);
    REQUIRE(list.get<int>(1) == 1);
    REQUIRE(list.get<int>(2) == 2);
    const sol::table item = list.get<sol::table>(3);
    REQUIRE(item.get<std::string>("k") == "v");

    const sol::table meta = root.get<sol::table>("meta");
    REQUIRE(meta.get<int>("count") == 2);
    REQUIRE(meta.get<bool>("flag") == false);
}

TEST_CASE("msgpack-lua: array16/array32/map16/map32/table 容器分支正常解码", "[unit][msgpack][lua]")
{
    sol::state lua;

    SECTION("array16")
    {
        const auto t = DecodeTable(lua, Bytes({0xdc, 0x00, 0x02, 0x01, 0x02}));
        REQUIRE(t.size() == 2);
        REQUIRE(t.get<int>(1) == 1);
        REQUIRE(t.get<int>(2) == 2);
    }

    SECTION("array32")
    {
        const auto t = DecodeTable(lua, Bytes({0xdd, 0x00, 0x00, 0x00, 0x02, 0x01, 0x02}));
        REQUIRE(t.size() == 2);
        REQUIRE(t.get<int>(1) == 1);
        REQUIRE(t.get<int>(2) == 2);
    }

    SECTION("map16")
    {
        const auto t = DecodeTable(lua, Bytes({0xde, 0x00, 0x01, 0xa1, 0x61, 0x01}));
        REQUIRE(t.get<int>("a") == 1);
    }

    SECTION("map32")
    {
        const auto t = DecodeTable(lua, Bytes({0xdf, 0x00, 0x00, 0x00, 0x01, 0xa1, 0x61, 0x01}));
        REQUIRE(t.get<int>("a") == 1);
    }

    SECTION("table(0xe0)")
    {
        const auto t = DecodeTable(lua, Bytes({0xe0, 0x00, 0x00, 0x00, 0x01, 0xa1, 0x61, 0x01}));
        REQUIRE(t.get<int>("a") == 1);
    }
}

TEST_CASE("msgpack-lua: 多次 unpack 后栈深度保持一致", "[unit][msgpack][lua][malformed]")
{
    sol::state lua;
    const int base = lua_gettop(lua.lua_state());

    for (int i = 0; i < 3; ++i)
    {
        std::error_code ec;
        auto values = gb::msgpack::unpack(lua, Bytes({0x81, 0xc1, 0x01}), ec);
        REQUIRE(static_cast<bool>(ec));
        REQUIRE(values.size() == 0);
        REQUIRE(lua_gettop(lua.lua_state()) == base);
    }

    std::error_code ec;
    auto values = gb::msgpack::unpack(lua, Bytes({0x92, 0x01, 0x02}), ec);
    REQUIRE_FALSE(ec);
    REQUIRE(values.size() == 1);
    const sol::table arr = values.get<sol::table>(0);
    REQUIRE(arr.size() == 2);
    REQUIRE(arr.get<int>(2) == 2);
    REQUIRE(lua_gettop(lua.lua_state()) == base + 1);
}
