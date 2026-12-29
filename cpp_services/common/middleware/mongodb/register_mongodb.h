#include "gb_base_prelude.h"
import gb.script.core;

#pragma once

/// 注册 MongoDB Lua API（在 _lua_() 中调用）。
///
/// 全局表 mongo，风格与 redis / pg 对齐：
/// @code
///   mongo.Connect({ host="127.0.0.1", port=27017,
///                   user="", password="", pool_size=4, op_threads=2 })
///   mongo.IsConnected() → boolean
///
///   -- 库名由业务代码自行定义（配置里不写库名/集合名）：
///   mongo.Use("gb_game")               -- 设置当前 Worker 的默认库，返回 bool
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
