// ============================================================================
// gb.server.game.app — game 服务的适配层：切片解析接口、NATS/TCP 处理器、适配器与 GameWorkerLogic/GameApp
// 分片（同目录 <模块名>-<分片>.cppm）：types（ISliceResolver）/ nats_handlers / adapters / tcp_handlers /
//                shard（GameShard）/ worker_logic（GameWorkerLogic）/ app（GameApp）
// 外部统一 import gb.server.game.app;；分片之间用 import :<name>;
// 注：protobuf 类前置声明位于模块全局片段（module; 段），各分片自动继承。
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>

class PlayerLoginResp;
class ClientMessage;
class PlayerOfflineNotify;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;
export module gb.server.game.app;
export import gb.base.metrics;
export import gb.contracts;
export import gb.middleware.etcd;
export import gb.middleware.redis;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.game.core;

export import :types;
export import :nats_handlers;
export import :adapters;
export import :tcp_handlers;
export import :shard;
export import :worker_logic;
export import :application;
