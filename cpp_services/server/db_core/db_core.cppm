// ============================================================================
// gb.server.db.core — db 服务的账号/鉴权、在线网关目录、选址与存储（纯逻辑视图）
// 分片（同目录 <模块名>-<分片>.cppm）：auth_types（错误码/结果与账号校验）/ gateway_directory（在线 gateway 目录）/ auth_service（AuthService）/
//                player_picker / group_ring / pg_catalog / pg_cluster / route_store / scene_store
// 外部统一 import gb.server.db.core;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.server.db.core;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.middleware.etcd;
export import gb.middleware.postgres;
export import gb.middleware.redis;
export import gb.net.base;

export import :auth_types;
export import :gateway_directory;
export import :auth_service;
export import :player_picker;
export import :group_ring;
export import :pg_catalog;
export import :pg_cluster;
export import :route_store;
export import :scene_store;
