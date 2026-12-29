#include "gb_base_prelude.h"
import gb.script.core;

#pragma once

/// 注册 Redis Lua API（在 _lua_() 中调用）。
///
/// 注册后 Lua 侧可使用全局 redis 表的异步 API：
/// @code
///   redis.Connect({host="127.0.0.1", port=6379})  -- 同步初始化连接池
///
///   -- 异步回调方式：
///   redis.AsyncSet("key", "value", function(err)
///       redis.AsyncGet("key", function(err2, val)
///           log.Info("got: " .. val)
///       end)
///   end)
///
///   -- 或使用 Lua 协程桥接：
///   local co = coroutine.create(function()
///       local err = redis.Await("Set", "key", "value")
///       local err2, val = redis.Await("Get", "key")
///       -- 语法糖等价写法：local err2, val = redis.SyncGet("key")
///       log.Info(val)
///   end)
///   coroutine.resume(co)
/// @endcode
/// 所有异步回调约定：callback(err, ...)，err="" 表示成功。
/// 未建连 / 参数非法时也会回调错误，避免协程 Await 永久挂起。
void register_redis(std::shared_ptr<Script>& scriptPtr);

/// 在受控关闭阶段关闭 Redis 连接池（释放 IO 线程等资源）。
/// 应在 Worker 任务排空后、Worker 线程 join 前调用。
void CloseRedisPool();
