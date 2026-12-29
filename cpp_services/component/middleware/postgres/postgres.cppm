// ============================================================================
// gb.middleware.postgres — PostgreSQL 配置/值模型/结果集/连接与连接池/PgConnection/PgConnectionGroup
// 分片（同目录 <模块名>-<分片>.cppm）：config / value / result / connection / pool / pg_connection / pg_group
// 外部统一 import gb.middleware.postgres;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.middleware.postgres;
export import gb.base.define;
export import gb.net.base;

export import :config;
export import :value;
export import :result;
export import :connection;
export import :pool;
export import :pg_connection;
export import :pg_group;
