// ============================================================================
// gb.runtime.router — 无锁实体路由表、Worker 路由表与 Router 门面
// 分片（同目录 <模块名>-<分片>.cppm）：lock_free_table（LockFreeRouteTable 双缓冲）/ route_table（RouteTable 与冻结快照）/ facade（Router）
// 外部统一 import gb.runtime.router;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.runtime.router;
export import gb.base.log;
export import gb.runtime.worker;

export import :lock_free_table;
export import :route_table;
export import :facade;
