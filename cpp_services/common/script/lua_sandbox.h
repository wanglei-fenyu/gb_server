#pragma once
// Lua 运行环境沙箱：按运行模式打开标准库并封堵逃逸入口。
//
//   - 生产（debug=false）：只开 base/string/table/math/bit32/coroutine/utf8 与受控 os/package；
//     关闭 io/ffi/debug/jit，禁用 load/loadstring/loadfile/dofile/string.dump，
//     os 仅保留 time/clock/date，require 只允许加载脚本根目录下的 .lua 模块。
//   - 开发/测试（debug=true 或兼容模式）：保持原有全量标准库与 package 搜索路径，
//     便于 LuaPanda 调试与既有 Lua 测试脚本（dofile/debug.traceback 等）。
#include <sol/sol.hpp>

#include <string>

namespace gb::lua_sandbox
{

/// 测试兼容模式：打开时按旧行为开放全部标准库（供 gb_tests Lua 套件使用）。
void SetTestCompat(bool enabled);
bool TestCompat();

/// 打开标准库。debug 或测试兼容模式下保持旧的全量库行为。
void OpenLibraries(sol::state& lua, bool debug_mode);

/// 严格模式下的 require 约束：package.path 限定在脚本根目录，剥离 C 加载器，
/// 包装 require 拒绝越界/非法模块名。必须在 OpenLibraries(debug=false) 之后调用。
bool ConfigureRequire(sol::state& lua, const std::string& script_root, std::string& err);

/// 模块名是否安全（仅允许 [A-Za-z0-9_.-/]，禁止 ..、绝对路径、盘符与反斜杠）。
bool IsSafeModuleName(std::string_view name);

} // namespace gb::lua_sandbox
