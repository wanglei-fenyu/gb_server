module;
#include <bsoncxx/builder/basic/array.hpp>
#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <bsoncxx/types.hpp>
#include <cstdint>

#include <string>
#include <cstddef>
#include <optional>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <mutex>
#include <thread>
module gb.assembly.middleware;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
namespace gb::mongo
{

namespace
{

constexpr int kMaxDepth = 64;

/// 仅当键恰为连续 1..len 且数量等于 len 时视为数组；空表返回 false（按文档处理）。
bool IsLuaArray(lua_State* L, int index, size_t& len)
{
    index = lua_absindex(L, index);
    len   = lua_rawlen(L, index);
    if (len == 0)
        return false;

    size_t count = 0;
    bool   ok    = true;
    lua_pushnil(L);
    while (lua_next(L, index) != 0)
    {
        if (lua_type(L, -2) != LUA_TNUMBER || !lua_isinteger(L, -2))
        {
            ok = false;
        }
        else
        {
            const lua_Integer k = lua_tointeger(L, -2);
            if (k < 1 || static_cast<size_t>(k) > len)
                ok = false;
        }
        ++count;
        lua_pop(L, 1);
        if (!ok)
        {
            lua_pop(L, 1); // 弹出 key
            break;
        }
    }
    return ok && count == len;
}

bool BuildLuaDocument(lua_State* L, int index, int depth,
                      std::optional<bsoncxx::document::value>& out, std::string& err);
bool BuildLuaArray(lua_State* L, int index, int depth,
                   std::optional<bsoncxx::array::value>& out, std::string& err);

bool AppendToDocument(bsoncxx::builder::basic::document& doc, const std::string& key,
                      lua_State* L, int index, int depth, std::string& err)
{
    using namespace bsoncxx::builder::basic;
    switch (lua_type(L, index))
    {
    case LUA_TNIL:
        doc.append(kvp(key, bsoncxx::types::b_null{}));
        return true;
    case LUA_TBOOLEAN:
        doc.append(kvp(key, lua_toboolean(L, index) != 0));
        return true;
    case LUA_TNUMBER:
        if (lua_isinteger(L, index))
            doc.append(kvp(key, static_cast<int64_t>(lua_tointeger(L, index))));
        else
            doc.append(kvp(key, static_cast<double>(lua_tonumber(L, index))));
        return true;
    case LUA_TSTRING:
    {
        size_t      n = 0;
        const char* s = lua_tolstring(L, index, &n);
        doc.append(kvp(key, std::string(s, n)));
        return true;
    }
    case LUA_TTABLE:
    {
        if (depth >= kMaxDepth)
        {
            err = "bson nesting depth exceeds limit";
            return false;
        }
        size_t len = 0;
        if (IsLuaArray(L, index, len))
        {
            std::optional<bsoncxx::array::value> sub;
            if (!BuildLuaArray(L, index, depth + 1, sub, err))
                return false;
            doc.append(kvp(key, sub->view()));
        }
        else
        {
            std::optional<bsoncxx::document::value> sub;
            if (!BuildLuaDocument(L, index, depth + 1, sub, err))
                return false;
            doc.append(kvp(key, sub->view()));
        }
        return true;
    }
    default:
        err = std::string("unsupported lua type for bson: ") + lua_typename(L, lua_type(L, index));
        return false;
    }
}

bool AppendToArray(bsoncxx::builder::basic::array& arr, lua_State* L, int index,
                   int depth, std::string& err)
{
    switch (lua_type(L, index))
    {
    case LUA_TNIL:
        arr.append(bsoncxx::types::b_null{});
        return true;
    case LUA_TBOOLEAN:
        arr.append(lua_toboolean(L, index) != 0);
        return true;
    case LUA_TNUMBER:
        if (lua_isinteger(L, index))
            arr.append(static_cast<int64_t>(lua_tointeger(L, index)));
        else
            arr.append(static_cast<double>(lua_tonumber(L, index)));
        return true;
    case LUA_TSTRING:
    {
        size_t      n = 0;
        const char* s = lua_tolstring(L, index, &n);
        arr.append(std::string(s, n));
        return true;
    }
    case LUA_TTABLE:
    {
        if (depth >= kMaxDepth)
        {
            err = "bson nesting depth exceeds limit";
            return false;
        }
        size_t len = 0;
        if (IsLuaArray(L, index, len))
        {
            std::optional<bsoncxx::array::value> sub;
            if (!BuildLuaArray(L, index, depth + 1, sub, err))
                return false;
            arr.append(sub->view());
        }
        else
        {
            std::optional<bsoncxx::document::value> sub;
            if (!BuildLuaDocument(L, index, depth + 1, sub, err))
                return false;
            arr.append(sub->view());
        }
        return true;
    }
    default:
        err = std::string("unsupported lua type for bson: ") + lua_typename(L, lua_type(L, index));
        return false;
    }
}

bool BuildLuaDocument(lua_State* L, int index, int depth,
                      std::optional<bsoncxx::document::value>& out, std::string& err)
{
    index = lua_absindex(L, index);
    if (!lua_istable(L, index))
    {
        err = "bson document must be a lua table";
        return false;
    }
    bsoncxx::builder::basic::document doc;
    lua_pushnil(L);
    while (lua_next(L, index) != 0)
    {
        // key = -2, value = -1
        if (lua_type(L, -2) != LUA_TSTRING)
        {
            lua_pop(L, 2);
            err = "bson document key must be string";
            return false;
        }
        size_t      klen = 0;
        const char* ks   = lua_tolstring(L, -2, &klen);
        std::string key(ks, klen);
        if (!AppendToDocument(doc, key, L, -1, depth, err))
        {
            lua_pop(L, 2);
            return false;
        }
        lua_pop(L, 1);
    }
    out = doc.extract();
    return true;
}

bool BuildLuaArray(lua_State* L, int index, int depth,
                   std::optional<bsoncxx::array::value>& out, std::string& err)
{
    index = lua_absindex(L, index);
    const size_t len = lua_rawlen(L, index);
    bsoncxx::builder::basic::array arr;
    for (size_t i = 1; i <= len; ++i)
    {
        lua_rawgeti(L, index, static_cast<lua_Integer>(i));
        const bool ok = AppendToArray(arr, L, -1, depth, err);
        lua_pop(L, 1);
        if (!ok)
            return false;
    }
    out = arr.extract();
    return true;
}

} // namespace

bool LuaToBsonDocument(lua_State* L, int index,
                       std::optional<bsoncxx::document::value>& out, std::string& err)
{
    if (!lua_istable(L, index))
    {
        err = "bson document must be a lua table";
        return false;
    }
    size_t len = 0;
    if (IsLuaArray(L, index, len))
    {
        err = "bson document expected, got array-like table";
        return false;
    }
    return BuildLuaDocument(L, index, 0, out, err);
}

bool LuaToBsonArray(lua_State* L, int index,
                    std::optional<bsoncxx::array::value>& out, std::string& err)
{
    if (!lua_istable(L, index))
    {
        err = "bson array must be a lua table";
        return false;
    }
    const int abs = lua_absindex(L, index);
    size_t len = 0;
    if (IsLuaArray(L, abs, len))
        return BuildLuaArray(L, abs, 0, out, err);

    // 空表按空数组处理（pipeline = {} 等场景）；带字符串键的表拒绝
    if (lua_rawlen(L, abs) == 0)
    {
        lua_pushnil(L);
        if (lua_next(L, abs) == 0)
        {
            out = bsoncxx::builder::basic::array{}.extract();
            return true;
        }
        lua_pop(L, 2);
    }
    err = "bson array expected, got document-like table";
    return false;
}

sol::object BsonDocumentToLua(lua_State* L, bsoncxx::document::view view)
{
    sol::table t = sol::state_view(L).create_table();
    for (const auto& element : view)
    {
        const auto  k = element.key();
        std::string key(k.data(), k.size());
        t[key] = BsonValueToLua(L, element.get_value());
    }
    return t;
}

sol::object BsonArrayToLua(lua_State* L, bsoncxx::array::view view)
{
    sol::table t = sol::state_view(L).create_table();
    size_t     i = 1;
    for (const auto& element : view)
    {
        t[i++] = BsonValueToLua(L, element.get_value());
    }
    return t;
}

sol::object BsonValueToLua(lua_State* L, const bsoncxx::types::bson_value::view& value)
{
    switch (value.type())
    {
    case bsoncxx::type::k_double:
        return sol::make_object(L, value.get_double().value);
    case bsoncxx::type::k_string:
    {
        const auto sv = value.get_string().value;
        return sol::make_object(L, std::string(sv.data(), sv.size()));
    }
    case bsoncxx::type::k_document:
        return BsonDocumentToLua(L, value.get_document().value);
    case bsoncxx::type::k_array:
        return BsonArrayToLua(L, value.get_array().value);
    case bsoncxx::type::k_binary:
    {
        const auto b = value.get_binary();
        return sol::make_object(L, std::string(reinterpret_cast<const char*>(b.bytes), b.size));
    }
    case bsoncxx::type::k_oid:
        return sol::make_object(L, value.get_oid().value.to_string());
    case bsoncxx::type::k_bool:
        return sol::make_object(L, value.get_bool().value);
    case bsoncxx::type::k_date:
        return sol::make_object(L, static_cast<int64_t>(value.get_date().value.count()));
    case bsoncxx::type::k_null:
    case bsoncxx::type::k_undefined:
        return sol::lua_nil;
    case bsoncxx::type::k_regex:
    {
        const auto  r = value.get_regex();
        sol::table  t = sol::state_view(L).create_table();
        t["regex"]   = std::string(r.regex.data(), r.regex.size());
        t["options"] = std::string(r.options.data(), r.options.size());
        return t;
    }
    case bsoncxx::type::k_int32:
        return sol::make_object(L, static_cast<int64_t>(value.get_int32().value));
    case bsoncxx::type::k_int64:
        return sol::make_object(L, static_cast<int64_t>(value.get_int64().value));
    case bsoncxx::type::k_timestamp:
    {
        const auto ts = value.get_timestamp();
        sol::table t  = sol::state_view(L).create_table();
        t["timestamp"] = static_cast<int64_t>(ts.timestamp);
        t["increment"] = static_cast<int64_t>(ts.increment);
        return t;
    }
    case bsoncxx::type::k_decimal128:
        return sol::make_object(L, value.get_decimal128().value.to_string());
    default:
        // code / symbol / codewscope / dbpointer / minkey / maxkey：返回 BSON 类型编号兜底
        return sol::make_object(L, static_cast<int>(value.type()));
    }
}

} // namespace gb::mongo
