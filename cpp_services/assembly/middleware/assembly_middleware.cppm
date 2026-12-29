// ============================================================================
// gb.assembly.middleware — 中间件 Lua API 装配（Redis/PG/Mongo/NATS/etcd 的注册入口）
// 分片（同目录 <模块名>-<分片>.cppm）：redis（注册入口 + 内部共享声明 + LuaCbBridge）/ postgres（注册与关闭）/
//                mongodb（注册入口与 Lua↔BSON 转换）/ nats_etcd（NATS/etcd 注册入口）
// 外部统一 import gb.assembly.middleware;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.assembly.middleware;
export import gb.base.define;
export import gb.base.log;
export import gb.middleware.redis;
export import gb.net.io;
export import gb.runtime.worker;
export import gb.script.core;

export import :redis;
export import :postgres;
export import :mongodb;
export import :nats_etcd;
