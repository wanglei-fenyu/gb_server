// ============================================================================
// gb.assembly.middleware : mongodb — register_mongodb 与 Lua 表 ↔ BSON 转换
// ============================================================================
module;
#include <source_location>
#include <memory>
#include <string>
#include <optional>
#include <bsoncxx/array/view.hpp>
#include <bsoncxx/document/view.hpp>
#include <bsoncxx/types/bson_value/view.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <sol/sol.hpp>

export module gb.assembly.middleware : mongodb;
import gb.base.define;
import gb.base.log;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.worker;
import gb.script.core;
export {
/// 注册 MongoDB Lua API（在 _lua_() 中调用）。
///
/// 全局表 mongo，风格与 redis / pg 对齐：
/// @code
///   mongo.Connect({ host="127.0.0.1", port=27017,
///                   user="", password="", pool_size=4, op_threads=2 })
///   mongo.IsConnected() → boolean
///
///   -- 库名由业务代码自行定义（配置里不写库名/集合名）：
///   mongo.Use("<cluster>_game")               -- 设置当前 Worker 的默认库，返回 bool
///   mongo.Database()                   -- 当前默认库，未设置返回 nil
///   local h = mongo.Db("activity")     -- 绑定库的句柄，不受 mongo.Use 影响
///
///   -- 异步回调（callback(err, result)，err="" 成功，回调在发起 Worker 线程执行）：
///   mongo.AsyncInsertOne("player_saves", { _id = pid, level = 1 }, function(err, ok) end)
///   mongo.AsyncFindOne("player_saves", { _id = pid }, function(err, doc) end)
///   h:AsyncUpdateOne("items", { _id = id }, { ["$set"] = { n = 2 } }, function(err, res) end)
///   -- 可选 opts 表放在 callback 前：{ limit=, skip=, sort={}, projection={} }
///   -- 更新类 opts：{ upsert = true }
///
///   -- Lua 协程写法：
///   local err, doc = mongo.Await("FindOne", "player_saves", { _id = pid })
///   local err, doc = h:Await("FindOne", "items", { _id = id })
/// @endcode
/// 说明：输入表在调用线程立即转为 BSON；回调结果在 Worker 线程转为 Lua 表。
/// 未设置库且未用 mongo.Db 句柄时，异步调用立即回调 "database not set" 错误；
/// db / collection 名会做合法性校验（非法立即回调错误，不进入 op 线程）。
void register_mongodb(std::shared_ptr<Script>& scriptPtr);

// ============================================================================
// cpp_services/assembly/middleware/assembly_middleware-mongodb.cppm — Lua 表 ↔ BSON 转换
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
} // export
