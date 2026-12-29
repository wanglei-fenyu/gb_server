// ============================================================================
// gb.server.game.app : shard — GameShard 分片状态
// ============================================================================
module;
#include <memory>
class PlayerLoginResp;
class ClientMessage;
class PlayerOfflineNotify;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.game.app : shard;
import :tcp_handlers;
import :nats_handlers;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
export {
// ============================================================================
// server/game/app/shard/game_app-shard.cppm — game 单个逻辑 Worker 的分片状态
//
// 每个逻辑 Worker 独占一片：玩家表、gate 选择器、登录编排与 NATS/TCP 适配层
// 只由所属分片线程访问（登录请求与玩家 TCP 消息都按 player_id % N 落同一片）。
// ============================================================================


namespace gb::game
{

struct GameShard
{
    std::shared_ptr<PlayerTable>      players;
    std::shared_ptr<GateSelector>     selector;
    std::shared_ptr<GameLoginService> login_service;
    std::shared_ptr<GameNatsHandlers> nats_handlers;
    std::shared_ptr<GameTcpHandlers>  tcp_handlers;
};

} // namespace gb::game
} // export
