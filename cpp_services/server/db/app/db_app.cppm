// ============================================================================
// gb.server.db.app — db 服务的 NATS 处理器、分片状态与 DbWorkerLogic/DbServer
// 分片（同目录 <模块名>-<分片>.cppm）：nats_handlers（DbNatsHandlers）/ shard（DbShard）/ app（DbWorkerLogic 与 DbServer）
// 外部统一 import gb.server.db.app;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.server.db.app;
export import gb.base.metrics;
export import gb.base.security;
export import gb.contracts;
export import gb.middleware.etcd;
export import gb.middleware.nats;
export import gb.middleware.redis;
export import gb.net.http;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.db.core;
export import gb.base.proto_fwd;

export import :nats_handlers;
export import :shard;
export import :application;
