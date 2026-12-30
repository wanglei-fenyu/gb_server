// ============================================================================
// gb.net.stream — 消息流协议（消息头/流控/传输实现/MessageStream）
// 分片（同目录 <模块名>-<分片>.cppm）：protocol（消息头校验）/ flow_control（流控）/
//                transport（ITransport + ByteStream + TCP/SSL/KCP 传输）/ message_stream（MessageStream）
// 外部统一 import gb.net.stream;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.net.stream;
export import gb.base.buffer;
export import gb.base.define;
export import gb.net.base;

export import :protocol;
export import :flow_control;
export import :transport;
export import :message_stream;
