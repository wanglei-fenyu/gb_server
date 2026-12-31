// ============================================================================
// gb.middleware.redis — Redis 配置/值树/连接封装/连接池/片归属目录/进程级运行时
// 分片（同目录 <模块名>-<分片>.cppm）：config（RedisConfig 与配置加载）/ value（RedisError/RedisValue 与跨平台 IO 句柄）/
//                connection（RedisConnection）/ pool（RedisConnectionPool）/ slice（片归属契约 SliceDirectory）/
//                runtime（RedisRuntime：所有 C++ 服务的进程级直连读写入口）
// 外部统一 import gb.middleware.redis;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.middleware.redis;
export import gb.base.define;
export import gb.base.log;
export import gb.net.base;

export import :config;
export import :value;
export import :connection;
export import :pool;
export import :slice;
export import :runtime;
