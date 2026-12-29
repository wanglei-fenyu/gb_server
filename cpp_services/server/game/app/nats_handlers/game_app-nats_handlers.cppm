// ============================================================================
// gb.server.game.app : nats_handlers — GameNatsHandlers NATS 处理器
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <memory>
#include <vector>
#include <utility>
class PlayerLoginResp;
class ClientMessage;
class PlayerOfflineNotify;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.game.app : nats_handlers;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
import :types;
export {
// ============================================================================
// server/game/app/nats_handlers/game_app-nats_handlers.cppm — game 侧 NATS 订阅适配层（薄）
//
// 只做：解码 proto → 调 GameLoginService → 组 ResponseMeta → 回包。
// 不含登录规则，规则全在 game_login_service 里。
// ============================================================================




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
} // export
