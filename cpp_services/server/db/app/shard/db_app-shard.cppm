// ============================================================================
// gb.server.db.app : shard — DbShard 分片状态
// ============================================================================
module;
#include <memory>

export module gb.server.db.app : shard;
import :nats_handlers;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.db.core;
import gb.base.proto_fwd;
export {
// ============================================================================
// server/db/app/shard/db_app-shard.cppm — db 单个逻辑 Worker 的分片状态
//
// db 的账号/会话/玩家数据都在外部 PG/Redis（无进程内状态），因此
// AuthService / RouteStore / PlayerPicker 进程内共享；只有 RouteTable
// 是内存视图，按 player_id 分片独占，7 个 subject 的请求按同一 key 落同片。
// ============================================================================


namespace gb::db
{

struct DbShard
{
    std::shared_ptr<RouteTable>     table;
    std::shared_ptr<DbNatsHandlers> nats_handlers;
};

} // namespace gb::db
} // export
