#include <lua.hpp>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sol/sol.hpp>
#include <string>

import gb.script.core;
import gb.test.common;

// ============================================================================
// tests/unit/script/lua_log_source_test.cpp — Lua 日志调用点（文件名 + 行号）单元测试
//
// 回归点：生产沙箱把 debug 标准库置 nil 后，旧实现用 debug.getinfo 取不到来源，
// log.Info/Error 全变成无文件名、无行号的日志。现改为 Lua 核心 API。
// ============================================================================




TEST_CASE("lua 日志来源: 生产沙箱下仍能取到脚本文件与行号", "[unit][lua][log]")
{
    sol::state lua;
    gb::lua_sandbox::OpenLibraries(lua, false); // 生产沙箱：debug = nil

    sol::object dbg = lua["debug"];
    const bool  debug_visible = dbg.valid() && dbg.get_type() != sol::type::nil;
    REQUIRE_FALSE(debug_visible);

    std::string got_file;
    int         got_line = 0;
    lua.set_function("probe", [&lua, &got_file, &got_line]() {
        const auto src = gb::LuaLogSourceAt(lua.lua_state(), 1); // 1 = 调用 probe 的 Lua 帧
        got_file = src.file;
        got_line = src.line;
    });

    static const char* code = "-- line 1\nprobe()\n";
    lua_State*         L    = lua.lua_state();
    REQUIRE(luaL_loadbufferx(L, code, std::char_traits<char>::length(code),
                             "@script/server/game/main.lua", "t") == LUA_OK);
    REQUIRE(lua_pcall(L, 0, 0, 0) == LUA_OK);

    CHECK(got_file == "script/server/game/main.lua");
    CHECK(got_line == 2);
}

TEST_CASE("lua 日志来源: 无 Lua 调用帧时安全退化", "[unit][lua][log]")
{
    sol::state lua;
    gb::lua_sandbox::OpenLibraries(lua, false);

    const auto too_deep = gb::LuaLogSourceAt(lua.lua_state(), 50);
    CHECK(too_deep.file.empty());
    CHECK(too_deep.line == 0);

    const auto null_state = gb::LuaLogSourceAt(nullptr, 1);
    CHECK(null_state.file.empty());
    CHECK(null_state.line == 0);
}
