// ============================================================================
// gb.server.game.core — game 服务的纯逻辑：玩家状态/登录编排/协议视图/玩家数据存储
// 分片（同目录 <模块名>-<分片>.cppm）：state（GamePlayer/PlayerTable/GateSelector）/ login（登录结构与 GameLoginService）/
//                protocol（protobuf ↔ 纯结构）/ data（PlayerData 与 MongoPlayerDataStore）
// 外部统一 import gb.server.game.core;；分片之间用 import :<name>;
// ============================================================================
module;
#include <chrono>
#include <system_error>
#include <asio/error.hpp>

class PlayerLoginReq;
class PlayerLoginResp;
class PlayerLoadResp;
class ClientMessage;
class EchoMessage;
class RouteRequest;
export module gb.server.game.core;
export import gb.middleware.etcd;

export import :state;
export import :login;
export import :protocol;
export import :data;
