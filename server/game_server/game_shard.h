#pragma once
// ============================================================================
// server/game_server/game_shard.h — game 单个逻辑 Worker 的分片状态
//
// 每个逻辑 Worker 独占一片：玩家表、gate 选择器、登录编排与 NATS/TCP 适配层
// 只由所属分片线程访问（登录请求与玩家 TCP 消息都按 player_id % N 落同一片）。
// ============================================================================
#include "game_login_service.h"
#include "game_nats_handlers.h"
#include "game_state.h"
#include "game_tcp_handlers.h"

#include <memory>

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
