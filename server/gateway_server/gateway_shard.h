#pragma once
// ============================================================================
// server/gateway_server/gateway_shard.h — gate 单个逻辑 Worker 的分片状态
//
// 每个逻辑 Worker 独占一片：会话表、等待回包表与消息处理器只由所属分片
// 线程访问（同玩家按 user_unique_id % N 固定落到同一片）。
// 跨片共享的是只读路由配置（ForwardRouter）与同组 game 的 TCP 专线
// （GameLinkManager，连接由 IO 线程收发，Send 线程安全）。
// ============================================================================
#include "gateway_handlers.h"
#include "gateway_state.h"

#include <memory>

namespace gb::gateway
{

struct GatewayShard
{
    std::shared_ptr<SessionTable>      sessions;
    std::shared_ptr<PendingReplyTable> pending;
    std::shared_ptr<GatewayHandlers>   handlers;
};

} // namespace gb::gateway
