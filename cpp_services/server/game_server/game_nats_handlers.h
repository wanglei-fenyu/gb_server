#include "gb_base_prelude.h"
import gb.net.io;

#pragma once
// ============================================================================
// server/game_server/game_nats_handlers.h — game 侧 NATS 订阅适配层（薄）
//
// 只做：解码 proto → 调 GameLoginService → 组 ResponseMeta → 回包。
// 不含登录规则，规则全在 game_login_service 里。
// ============================================================================
#include "game_login_service.h"


#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class PlayerLoginResp;

namespace gb::game
{

class GameNatsHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<GameLoginService> login;
        int group{0};
        int instance{0};
    };

    explicit GameNatsHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();
    std::string Subject() const;

private:
    void OnPlayerLogin(const gb::Meta& meta, const std::vector<uint8_t>& data,
                       const std::string& reply_to);

    static gb::Meta ResponseMeta(const gb::Meta& req);
    void Reply(const std::string& reply_to, const gb::Meta& req,
               const PlayerLoginResp& resp);

    Deps deps_;
};

} // namespace gb::game
