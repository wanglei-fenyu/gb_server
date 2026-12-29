// ============================================================================
// gb.base.config — 配置值解析（env:/file:）、集群命名规则与 ConfigLoader
// 分片（同目录 <模块名>-<分片>.cppm）：config_value（ResolveValue/ResolveSecret 与集群命名）/ config_loader（Endpoint/EndpointKind 与 ConfigLoader）
// 外部统一 import gb.base.config;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.base.config;
export import gb.base.misc;

export import :config_value;
export import :config_loader;
