module;
#include <google/protobuf/message.h>

#include <string>
#include <string_view>
#include <atomic>
#include <stdexcept>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.script.core;
import gb.base.buffer;
namespace gb::lua_sandbox
{

namespace
{

std::atomic<bool> g_test_compat{false};

} // namespace

void SetTestCompat(bool enabled)
{
    g_test_compat.store(enabled, std::memory_order_release);
}

bool TestCompat()
{
    return g_test_compat.load(std::memory_order_acquire);
}

bool IsSafeModuleName(std::string_view name)
{
    if (name.empty() || name.size() > 200)
        return false;
    if (name.find("..") != std::string_view::npos)
        return false;
    if (name.front() == '/' || name.front() == '\\' || name.front() == '.')
        return false;
    for (const char c : name)
    {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '-' || c == '.' || c == '/')
            continue;
        return false;
    }
    return true;
}

void OpenLibraries(sol::state& lua, bool debug_mode)
{
    if (debug_mode || TestCompat())
    {
        // 开发/测试：保持历史行为，开放全部标准库（含调试器与 Lua 测试所需能力）。
        lua.open_libraries(sol::lib::base, sol::lib::package, sol::lib::string, sol::lib::table,
            sol::lib::os, sol::lib::bit32, sol::lib::coroutine, sol::lib::count, sol::lib::debug,
            sol::lib::ffi, sol::lib::io, sol::lib::jit, sol::lib::math, sol::lib::utf8);
        return;
    }

    // 生产沙箱：仅开业务逻辑需要的库；io/ffi/debug/jit 不打开。
    lua.open_libraries(sol::lib::base, sol::lib::package, sol::lib::string, sol::lib::table,
        sol::lib::os, sol::lib::bit32, sol::lib::coroutine, sol::lib::math, sol::lib::utf8);

    // 用 Lua prelude 完成全局收敛（比在 C++ 侧改 globals 代理更可靠）：
    //   - 移除动态加载入口 load/loadstring/loadfile/dofile 与 string.dump
    //   - os 仅保留 time/clock/date
    //   - 剥离 package.loadlib/cpath 与 C 扩展搜索器
    static const char* kHardenPrelude = R"LUA(
local _os = os
os = {
    time  = _os and _os.time,
    clock = _os and _os.clock,
    date  = _os and _os.date,
}
io = nil
debug = nil
ffi = nil
jit = nil
load = nil
loadstring = nil
loadfile = nil
dofile = nil
if string then string.dump = nil end
if package then
    package.loadlib = nil
    package.cpath = ""
    local old = package.searchers
    package.searchers = old and { old[1], old[2] } or {}
end
)LUA";
    lua_State* L = lua.lua_state();
    const int  top = lua_gettop(L);
    if (luaL_loadbufferx(L, kHardenPrelude, std::char_traits<char>::length(kHardenPrelude),
                         "@sandbox_harden", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, 0) != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        lua_settop(L, top);
        // 沙箱加固失败不应静默：抛出异常由调用方/启动流程暴露
        throw std::runtime_error(std::string("lua sandbox harden failed: ") + (msg ? msg : "unknown"));
    }
    lua_settop(L, top);
}

bool ConfigureRequire(sol::state& lua, const std::string& script_root, std::string& err)
{
    std::string root = script_root;
    for (char& c : root)
    {
        if (c == '\\')
            c = '/';
    }
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    if (root.empty())
    {
        err = "脚本根目录为空，无法配置 require";
        return false;
    }

    sol::table globals = lua.globals();
    sol::object pkg_obj = globals["package"];
    if (!pkg_obj.valid() || !pkg_obj.is<sol::table>())
    {
        err = "package 标准库未打开，无法配置 require";
        return false;
    }
    sol::table pkg = pkg_obj.as<sol::table>();
    pkg.raw_set("path", root + "/?.lua;" + root + "/?/init.lua");

    // 用纯 Lua 包装 require：模块名校验 + 调用原 require，出错走标准 Lua error（不抛 C++ 异常）
    static const char* kRequirePrelude = R"LUA(
local _gb_orig_require = require
local function _gb_valid_module(name)
    if type(name) ~= 'string' then return false end
    if #name == 0 or #name > 200 then return false end
    if name:find('..', 1, true) then return false end
    local first = name:sub(1, 1)
    if first == '/' or first == '\\' or first == '.' then return false end
    if name:find('[^%w_%-%./]') ~= nil then return false end
    return true
end
require = function(name)
    if not _gb_valid_module(name) then
        error("require: invalid or out-of-root module name '" .. tostring(name) .. "'", 2)
    end
    return _gb_orig_require(name)
end
)LUA";
    lua_State* L = lua.lua_state();
    const int  top = lua_gettop(L);
    if (luaL_loadbufferx(L, kRequirePrelude, std::char_traits<char>::length(kRequirePrelude),
                         "@require_prelude", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, 0) != LUA_OK)
    {
        const char* msg = lua_tostring(L, -1);
        err = std::string("配置 require 失败: ") + (msg ? msg : "load error");
        lua_settop(L, top);
        return false;
    }
    lua_settop(L, top);
    return true;
}

} // namespace gb::lua_sandbox
