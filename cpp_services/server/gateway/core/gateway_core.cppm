// ============================================================================
// gb.server.gateway.core — gateway 服务的纯逻辑：gate 链路视图/转发决策/会话表
// 分片（同目录 <模块名>-<分片>.cppm）：game_link（GameLink 与增量对比）/ forward（ForwardRouter 转发决策与 route.del 定向 db 目标选择）/ session（会话、心跳与待回包表）
// 外部统一 import gb.server.gateway.core;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.server.gateway.core;
export import gb.contracts;
export import gb.net.io;

export import :game_link;
export import :forward;
export import :session;
