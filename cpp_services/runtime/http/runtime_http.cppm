// ============================================================================
// gb.runtime.http — HTTP 协程等待器、HTTP(S) 客户端（移植 Simple-Web-Server）与 Lua 路由桥
// 分片（同目录 <模块名>-<分片>.cppm）：await（HttpCallAwaiter 协程桥）/ client（ClientBase + HTTP/HTTPS Client 特化）/
//                lua_bridge（HttpLuaBridge 与 register_http）
// 外部统一 import gb.runtime.http;；分片之间用 import :<name>;
// 注：Client<HTTP>/Client<HTTPS> 特化与 ClientBase 合并为同一分片，避免 MSVC 跨分片特化编译时间膨胀。
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.runtime.http;
export import gb.base.handoff;
export import gb.base.log;
export import gb.base.trace;
export import gb.contracts;
export import gb.net.base;
export import gb.net.http;
export import gb.runtime.network;
export import gb.runtime.worker;
export import gb.script.core;

export import :await;
export import :client;
export import :lua_bridge;
