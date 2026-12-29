// ============================================================================
// gb.middleware.mongodb — MongoDB 配置、错误/选项类型与 MongoManager 异步管理器
// 分片（同目录 <模块名>-<分片>.cppm）：config（MongoConfig 与配置加载）/ types（错误码、结果与选项结构）/
//                manager（MongoManager 与 CloseMongo）
// 外部统一 import gb.middleware.mongodb;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>
export module gb.middleware.mongodb;
export import gb.base.misc;

export import :config;
export import :types;
export import :manager;
