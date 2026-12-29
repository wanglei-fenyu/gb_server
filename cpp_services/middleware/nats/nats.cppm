// ============================================================================
// gb.middleware.nats — NATS 错误/结果类型、NatsManager、分片订阅分发与内部载荷辅助
// 分片（同目录 <模块名>-<分片>.cppm）：types（错误码/结果/处理器类型与订阅上下文）/ manager（NatsManager）/
//                dispatch（NatsShardHandlerTable 与 Worker 解析）/ internal（载荷封装、TLS/PendingRequest/NatsShardSub 与 worker 钩子）
// 外部统一 import gb.middleware.nats;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.middleware.nats;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.base.msgpack;
export import gb.base.timer;
export import gb.base.trace;
export import gb.net.io;
export import gb.base.proto_fwd;

export import :types;
export import :manager;
export import :dispatch;
export import :internal;
