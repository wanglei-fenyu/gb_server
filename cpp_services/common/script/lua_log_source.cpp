module;
#include "gb_base_prelude.h"
#include <google/protobuf/message.h>

module gb.script.core;
import gb.base.buffer;
namespace gb
{

LuaLogSource LuaLogSourceAt(lua_State* L, int level)
{
    LuaLogSource out;
    if (!L || level < 0)
        return out;

    lua_Debug ar{};
    if (!lua_getstack(L, level, &ar))
        return out;
    if (!lua_getinfo(L, "Sl", &ar))
        return out;

    if (ar.short_src)
    {
        out.file = ar.short_src;
        if (!out.file.empty() && (out.file.front() == '@' || out.file.front() == '='))
            out.file.erase(out.file.begin());
        std::replace(out.file.begin(), out.file.end(), '\\', '/');
    }
    out.line = ar.currentline;
    if (out.file.empty())
        out.line = 0;
    return out;
}

} // namespace gb
