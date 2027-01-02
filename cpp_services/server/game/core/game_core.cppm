// ============================================================================
// gb.server.game.core — game 服务的纯逻辑：玩家状态/登录编排/协议视图/玩家数据存储/路由上报
// 分片（同目录 <模块名>-<分片>.cppm）：state（GamePlayer/PlayerTable/GateSelector）/ login（登录结构与 GameLoginService）/
//                protocol（protobuf ↔ 纯结构）/ data（PlayerData、MongoPlayerDataStore 与 PlayerDataSessions）/
//                route（route.set 的 db 所有权目标与重试）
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
export import :route;
