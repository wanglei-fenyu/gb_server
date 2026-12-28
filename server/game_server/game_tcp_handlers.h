#pragma once
// ============================================================================
// server/game_server/game_tcp_handlers.h — gate↔game 专线 TCP 适配层（薄）
//
// gate 与同组 game 之间走 TCP 直连，帧格式沿用现有的
// MessageHeader + Meta(30B) + protobuf body，复用 NetworkManager 的
// Listen/Dispatch/Send，不另起一套协议栈。
//
// 本层只做：注册监听 → 校验玩家是否在本实例 → 组 echo 回包；
//           收到 gate 的离线通知时按 epoch 校验后移出本片 PlayerTable。
// 玩家状态规则在 game_state，协议转换在 game_protocol。
// ============================================================================
#include "game_state.h"
#include "observability/metric_game.h"
#include "network/io/message_meta.h"
#include "network/io/session.h"
#include "network/router/message_catalog.h"

#include <cstdint>
#include <memory>

class ClientMessage;
class PlayerOfflineNotify;

namespace gb::game
{

class GameTcpHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<PlayerTable>            players;
        std::shared_ptr<gb::net::MessageCatalog> catalog;
        int                                     group{0};
        int                                     instance{0};
    };

    explicit GameTcpHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

private:
    void OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session,
                         const ClientMessage& msg);
    void OnPlayerOffline(const gb::Meta& meta, const gb::SessionPtr& session,
                         const PlayerOfflineNotify& msg);

    Deps deps_;
    gb::metrics::GameMetrics metrics_;
};

} // namespace gb::game
