// ============================================================================
// gb.net.io — 网络 IO 层（协议元数据/打包/IO 线程池/定时器/Session/监听/Server/Client）
// 分片（同目录 <模块名>-<分片>.cppm）：protocol / pack / io_pool / timer_worker / session / listener / server / client
// 外部统一 import gb.net.io;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.net.io;
export import gb.base.buffer;
export import gb.base.define;
export import gb.base.log;
export import gb.base.msgpack;
export import gb.net.base;
export import gb.net.stream;
export import gb.base.proto_fwd;

export import :protocol;
export import :pack;
export import :io_pool;
export import :timer_worker;
export import :session;
export import :listener;
export import :server;
export import :client;
