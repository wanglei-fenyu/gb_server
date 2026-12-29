#pragma once
// ============================================================================
// common/middleware/mongodb/lua_bson.h — Lua 表 ↔ BSON 转换
//
// 约定（与 Lua 5.4 整数语义配合，保证雪花 ID 等 int64 精确往返）：
//   - Lua integer → BSON int64；Lua number(浮点) → BSON double
//   - Lua string → BSON string；boolean → bool；nil → null
//   - 表：键为连续 1..n 且无其它键 → BSON array；其余非空表 → BSON document
//     （空表视为空 document；document 的键必须是字符串）
//   - 嵌套深度上限 64
//   - BSON int32/int64 → Lua integer；double → Lua number；null → nil
//   - ObjectId → 24 位十六进制字符串；Date → 毫秒整数；Decimal128 → 字符串
//   - Binary → Lua 字符串（原始字节）；Regex → { regex=, options= }
//   - Document → 表；Array → 表（1..n）
// ============================================================================
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <sol/sol.hpp>

#include <optional>
#include <string>

namespace gb::mongo
{

/// Lua 表（必须为 document 形态）→ BSON document。
bool LuaToBsonDocument(lua_State* L, int index,
                       std::optional<bsoncxx::document::value>& out, std::string& err);

/// Lua 表（数组形态：键为连续 1..n；空表按空数组处理）→ BSON array。
/// 用于聚合 pipeline、更新 pipeline、批量插入文档列表等。
bool LuaToBsonArray(lua_State* L, int index,
                    std::optional<bsoncxx::array::value>& out, std::string& err);

/// BSON 值 / 文档 / 数组 → Lua 对象（返回 sol::object 会提升到 Lua 栈顶）。
sol::object BsonValueToLua(lua_State* L, const bsoncxx::types::bson_value::view& value);
sol::object BsonDocumentToLua(lua_State* L, bsoncxx::document::view view);
sol::object BsonArrayToLua(lua_State* L, bsoncxx::array::view view);

} // namespace gb::mongo
