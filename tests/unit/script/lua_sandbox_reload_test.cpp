#include <functional>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <concurrentqueue.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <future>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <utility>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <lua.hpp>
#include <asio.hpp>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <climits>
#include <iostream>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <deque>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sol/sol.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <cstdlib>

import gb.runtime.worker;
import gb.script.core;
import gb.test.common;

// ============================================================================
// tests/unit/script/lua_sandbox_reload_test.cpp — Lua 沙箱与热重载预检测试
//
// 覆盖：
//   - 生产沙箱：io/debug/ffi/jit 关闭，os 仅保留 time/clock/date，
//     load/loadstring/loadfile/dofile/string.dump 禁用，package.loadlib 剥离
//   - require 限定在脚本根目录，拒绝 ../ 与非合法模块名
//   - 脚本快照扫描（sha256 指纹随内容变化）、临时状态预检编译（语法错误定位到文件）
//   - LuaReloadManager：dry_run 成功/失败、无 last-good 时 rollback 拒绝
// ============================================================================




namespace
{

namespace fs = std::filesystem;

struct TempScriptDir
{
    fs::path root;

    TempScriptDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("gb_lua_test_" + std::to_string(stamp));
        fs::create_directories(root);
    }

    ~TempScriptDir()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void Write(const std::string& rel, const std::string& content) const
    {
        const fs::path p = root / rel;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary);
        out << content;
    }
};

struct CompatGuard
{
    bool old;
    CompatGuard() : old(gb::lua_sandbox::TestCompat()) { gb::lua_sandbox::SetTestCompat(false); }
    ~CompatGuard() { gb::lua_sandbox::SetTestCompat(old); }
};

bool IsNilOrMissing(const sol::state& lua, const char* name)
{
    sol::object obj = const_cast<sol::state&>(lua)[name];
    return !obj.valid() || obj.get_type() == sol::type::nil;
}

bool IsNilField(sol::table tbl, const char* name)
{
    sol::object obj = tbl[name];
    return !obj.valid() || obj.get_type() == sol::type::nil;
}

} // namespace

TEST_CASE("lua sandbox: 生产模式关闭危险库并保留白名单", "[unit][lua][sandbox]")
{
    CompatGuard guard;
    sol::state lua;
    gb::lua_sandbox::OpenLibraries(lua, false);

    REQUIRE(IsNilOrMissing(lua, "io"));
    REQUIRE(IsNilOrMissing(lua, "debug"));
    REQUIRE(IsNilOrMissing(lua, "ffi"));
    REQUIRE(IsNilOrMissing(lua, "jit"));

    // 动态代码加载入口全部移除
    REQUIRE(IsNilOrMissing(lua, "load"));
    REQUIRE(IsNilOrMissing(lua, "loadstring"));
    REQUIRE(IsNilOrMissing(lua, "loadfile"));
    REQUIRE(IsNilOrMissing(lua, "dofile"));
    auto dump_type = lua.safe_script("return type(string.dump)", sol::script_pass_on_error);
    REQUIRE(dump_type.valid());
    REQUIRE(dump_type.get<std::string>(0) == "nil");

    // os 只保留只读时间函数
    sol::table os = lua["os"];
    REQUIRE(os["time"].get_type() == sol::type::function);
    REQUIRE(os["clock"].get_type() == sol::type::function);
    REQUIRE(os["date"].get_type() == sol::type::function);
    REQUIRE(IsNilField(os, "execute"));
    REQUIRE(IsNilField(os, "getenv"));
    REQUIRE(IsNilField(os, "remove"));
    REQUIRE(IsNilField(os, "rename"));

    // package 剥离 C 扩展加载
    sol::table pkg = lua["package"];
    REQUIRE(IsNilField(pkg, "loadlib"));

    // 基础库仍可用
    auto r = lua.safe_script("return string.format('%d', 1 + 2)", sol::script_pass_on_error);
    REQUIRE(r.valid());
    REQUIRE(r.get<std::string>(0) == "3");
}

TEST_CASE("lua sandbox: require 只能加载脚本根目录内模块", "[unit][lua][sandbox]")
{
    CompatGuard guard;
    TempScriptDir dir;
    dir.Write("ok.lua", "return 42\n");
    dir.Write("sub/mod.lua", "return 'sub-mod'\n");

    sol::state lua;
    gb::lua_sandbox::OpenLibraries(lua, false);
    std::string err;
    REQUIRE(gb::lua_sandbox::ConfigureRequire(lua, dir.root.generic_string(), err));

    auto ok = lua.safe_script("return require('ok')", sol::script_pass_on_error);
    REQUIRE(ok.valid());
    REQUIRE(ok.get<int>(0) == 42);

    auto sub = lua.safe_script("return require('sub.mod')", sol::script_pass_on_error);
    REQUIRE(sub.valid());
    REQUIRE(sub.get<std::string>(0) == "sub-mod");

    // 越界路径与非法模块名直接报错
    auto evil = lua.safe_script("return require('../evil')", sol::script_pass_on_error);
    REQUIRE_FALSE(evil.valid());

    auto abs = lua.safe_script("return require('/etc/passwd')", sol::script_pass_on_error);
    REQUIRE_FALSE(abs.valid());

    auto missing = lua.safe_script("return require('no_such_module')", sol::script_pass_on_error);
    REQUIRE_FALSE(missing.valid());
}

TEST_CASE("lua reload: 快照扫描指纹稳定且随修改变化", "[unit][lua][reload]")
{
    TempScriptDir dir;
    dir.Write("main.lua", "log.Info('v1')\n");
    dir.Write("lib/a.lua", "return 1\n");

    gb::lua_reload::Snapshot s1;
    std::string err;
    REQUIRE(gb::lua_reload::ScanScripts(dir.root.generic_string(), s1, err));
    REQUIRE(s1.files.size() == 2);
    REQUIRE(s1.files.count("main.lua") == 1);
    REQUIRE(s1.files.count("lib/a.lua") == 1);
    REQUIRE(s1.fingerprint.size() == 64);
    REQUIRE(s1.ShortVersion().rfind("src#", 0) == 0);

    gb::lua_reload::Snapshot s2;
    REQUIRE(gb::lua_reload::ScanScripts(dir.root.generic_string(), s2, err));
    REQUIRE(s2.fingerprint == s1.fingerprint);

    dir.Write("lib/a.lua", "return 2\n");
    gb::lua_reload::Snapshot s3;
    REQUIRE(gb::lua_reload::ScanScripts(dir.root.generic_string(), s3, err));
    REQUIRE(s3.fingerprint != s1.fingerprint);
}

TEST_CASE("lua reload: 预检编译能定位语法错误且不执行脚本", "[unit][lua][reload]")
{
    TempScriptDir dir;
    dir.Write("main.lua", "local function ok() return 1 end\n");
    dir.Write("sub/bad.lua", "local x = \n");

    gb::lua_reload::Snapshot snap;
    std::string err;
    REQUIRE(gb::lua_reload::ScanScripts(dir.root.generic_string(), snap, err));
    REQUIRE_FALSE(gb::lua_reload::CompileSnapshot(snap, err));
    REQUIRE(err.find("sub/bad.lua") != std::string::npos);

    // 仅语法合法（含运行期必错的调用）时预检通过：预检只编译不执行
    dir.Write("sub/bad.lua", "return 1\n");
    dir.Write("main.lua", "this_function_does_not_exist()\n");
    gb::lua_reload::Snapshot snap2;
    REQUIRE(gb::lua_reload::ScanScripts(dir.root.generic_string(), snap2, err));
    REQUIRE(gb::lua_reload::CompileSnapshot(snap2, err));
}

TEST_CASE("lua reload: manager dry_run 成功/失败与无快照回滚拒绝", "[unit][lua][reload]")
{
    CompatGuard guard;
    TempScriptDir dir;
    dir.Write("main.lua", "local x = 1\n");

    auto& mgr = gb::lua_reload::LuaReloadManager::Instance();
    const auto old_cfg = gb::lua_reload::GetConfig();
    gb::lua_reload::Config cfg;
    cfg.script_root = dir.root.generic_string();
    cfg.watch       = false;
    cfg.debug       = false;
    gb::lua_reload::OverrideConfigForTest(cfg);

    // dry_run：只扫描+预检，不切换 Worker
    auto rr = mgr.Reload(true, {});
    REQUIRE(rr.ok);
    REQUIRE(rr.dry_run);
    REQUIRE(rr.to.rfind("src#", 0) == 0);

    // 语法错误：预检失败，返回错误且不切换
    dir.Write("main.lua", "function broken( \n");
    auto bad = mgr.Reload(true, {});
    REQUIRE_FALSE(bad.ok);
    REQUIRE(bad.error.find("compile failed") != std::string::npos);

    // 尚无成功热载的 last-good 快照：rollback 拒绝
    auto rb = mgr.Rollback({});
    REQUIRE_FALSE(rb.ok);
    REQUIRE(rb.error.find("last-good") != std::string::npos);

    gb::lua_reload::OverrideConfigForTest(old_cfg);
}

TEST_CASE("lua reload: 主线程入口默认通用脚本且可按外部配置切换", "[unit][lua][reload]")
{
    const auto old_cfg = gb::lua_reload::GetConfig();

    // 缺省：主线程走通用脚本，普通 Worker 走业务入口
    gb::lua_reload::Config defaults;
    CHECK(gb::lua_reload::ResolveWorkerEntry(defaults, true) == "common/main_worker.lua");
    CHECK(gb::lua_reload::ResolveWorkerEntry(defaults, false) == "main.lua");
    defaults.main_entry.clear();
    CHECK(gb::lua_reload::ResolveWorkerEntry(defaults, true) == "common/main_worker.lua");

    // 业务入口与主线程入口彼此独立；外部可把主线程入口切成任意脚本（如业务脚本）
    gb::lua_reload::Config custom;
    custom.entry      = "server/game/main.lua";
    custom.main_entry = "common/main_worker.lua";
    CHECK(gb::lua_reload::ResolveWorkerEntry(custom, true) == "common/main_worker.lua");
    CHECK(gb::lua_reload::ResolveWorkerEntry(custom, false) == "server/game/main.lua");
    custom.main_entry = "server/game/main.lua";
    CHECK(gb::lua_reload::ResolveWorkerEntry(custom, true) == "server/game/main.lua");

    // 覆盖配置时 main_entry 归一化：反斜杠转 /、去 ./；空值回退默认通用脚本
    custom.main_entry = ".\\common\\custom_main.lua";
    gb::lua_reload::OverrideConfigForTest(custom);
    CHECK(gb::lua_reload::GetConfig().main_entry == "common/custom_main.lua");
    CHECK(gb::lua_reload::GetConfig().entry == "server/game/main.lua");
    CHECK(gb::lua_reload::ResolveWorkerEntry(gb::lua_reload::GetConfig(), true) == "common/custom_main.lua");
    CHECK(gb::lua_reload::ResolveWorkerEntry(gb::lua_reload::GetConfig(), false) == "server/game/main.lua");

    gb::lua_reload::Config empty_main;
    empty_main.entry = "server/x/main.lua";
    gb::lua_reload::OverrideConfigForTest(empty_main);
    CHECK(gb::lua_reload::GetConfig().main_entry == "common/main_worker.lua");

    gb::lua_reload::OverrideConfigForTest(old_cfg);
}
