#pragma once
#include <string>

struct lua_State;

namespace gb
{

/// Lua 日志调用点的来源信息。file 为脚本路径（已去掉 Lua 的 @ / = 来源标记、
/// 统一为正斜杠），取不到时为空且 line 为 0。
struct LuaLogSource
{
    std::string file;
    int         line = 0;
};

/// 取 Lua 调用栈上第 level 层的位置：0 = 当前 C 函数，1 = 调用该 C 函数的 Lua 帧。
///
/// 刻意使用 Lua 核心 API lua_getstack / lua_getinfo，而不是 debug.getinfo：
/// 生产沙箱（lua.debug=false）会把 debug 标准库置 nil，但核心 API 始终可用。
LuaLogSource LuaLogSourceAt(lua_State* L, int level = 1);

} // namespace gb
