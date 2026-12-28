#pragma once
// ============================================================================
// server/db_server/db_shard.h — db 单个逻辑 Worker 的分片状态
//
// db 的账号/会话/玩家数据都在外部 PG/Redis（无进程内状态），因此
// AuthService / RouteStore / PlayerPicker 进程内共享；只有 RouteTable
// 是内存视图，按 player_id 分片独占，7 个 subject 的请求按同一 key 落同片。
// ============================================================================
#include "db_nats_handlers.h"
#include "route_store.h"

#include <memory>

namespace gb::db
{

struct DbShard
{
    std::shared_ptr<RouteTable>     table;
    std::shared_ptr<DbNatsHandlers> nats_handlers;
};

} // namespace gb::db
