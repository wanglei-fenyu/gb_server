#pragma once
// ============================================================================
// server/game_server/game_tcp_handlers.h — gate↔game 专线 TCP 适配层（薄）
//
// gate 与同组 game 之间走 TCP 直连，帧格式沿用现有的
// MessageHeader + Meta(30B) + protobuf body，复用 NetworkManager 的
// Listen/Dispatch/Send，不另起一套协议栈。
//
// 本层只做：注册监听 → 校验玩家是否在本实例 → 组 echo 回包。
// 玩家状态规则在 game_state，协议转换在 game_protocol。
// ============================================================================
#include "game_state.h"
#include "network/io/session.h"
#include "network/router/message_catalog.h"

#include <cstdint>
#include <memory>

class ClientMessage;

namespace gb::game
{

class GameTcpHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<PlayerTable>            players;
        std::shared_ptr<gb::net::MessageCatalog> catalog;
    };

    explicit GameTcpHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

private:
    void OnClientMessage(const gb::SessionPtr& session, const ClientMessage& msg);

    Deps deps_;
};

} // namespace gb::game
