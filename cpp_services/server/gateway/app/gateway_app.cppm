// ============================================================================
// gb.server.gateway.app — gateway 服务的适配层：gate 链路管理、处理器、服务发现、Worker 逻辑与 GatewayApp
// 分片（同目录 <模块名>-<分片>.cppm）：link（GameLinkManager）/ handlers（GatewayHandlers）/ shard（GatewayShard）/
//                discovery（GameDiscovery）/ worker_logic（GatewayWorkerLogic）/ app（GatewayApp）
// 外部统一 import gb.server.gateway.app;；分片之间用 import :<name>;
// 注：protobuf 类前置声明位于模块全局片段（module; 段），各分片自动继承。
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>

class Ping;
class Pong;
class ClientMessage;
class EchoMessage;
class MailSend;
class ChatMessage;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;
export module gb.server.gateway.app;
export import gb.base.metrics;
export import gb.contracts;
export import gb.middleware.etcd;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.gateway.core;
export import gb.base.proto_fwd;

export import :link;
export import :handlers;
export import :shard;
export import :discovery;
export import :worker_logic;
export import :application;
