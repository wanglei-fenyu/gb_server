// ============================================================================
// gb.net.http — 轻量 HTTP 服务端库（状态码/HTTP 工具/锁/加解密/JSON 应答/Server）
// 分片（同目录 <模块名>-<分片>.cppm）：status（状态码）/ utility（大小写无关表头与请求响应消息）/ lock（ScopeRunner）/
//                crypto（Base64/Crypto）/ api（JSON 应答与 SendJson）/ server（ServerBase 与 Server<HTTP>）/ https（Server<HTTPS>）
// 外部统一 import gb.net.http;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.net.http;
export import gb.base.buffer;
export import gb.base.trace;
export import gb.net.base;

export import :status;
export import :utility;
export import :lock;
export import :crypto;
export import :api;
export import :server;
export import :https;
