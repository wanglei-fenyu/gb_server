#pragma once
// ============================================================================
// server/game_server/GameApp.h — game 服务进程
//
// 只负责「组装」：读配置 → 构造各模块 → 注入逻辑 Worker。
// 不含业务规则，规则在 game_login_service / game_state / game_*_handlers。
//
// 一次登录的模块链路：
//   login(Go) --NATS gb.game.<g>.<i>.player.login--> GameNatsHandlers
//      -> GameLoginService
//         -> NatsPlayerLoader   (gb.player.load)
//         -> PlayerTable         (本实例玩家)
//         -> GateSelector        (同组 gate)
//         -> NatsRouteReporter  (gb.player.route.set，db 写花名册)
//   gate --TCP 专线--> GameTcpHandlers -> EchoMessage 原路回包
//   GameWorkerLogic.OnTick -> EtcdLoadReporter (上报负载给 route.pick)
// ============================================================================
#include "GameWorkerLogic.h"
#include "app/server_app.h"

#include "game_login_service.h"
#include "game_nats_client.h"
#include "game_nats_handlers.h"
#include "game_state.h"
#include "game_tcp_handlers.h"

#include <memory>

class GameApp : public ServerApp
{
public:
    GameApp(int argc, char* argv[]);
    ~GameApp() override = default;

protected:
    int OnServerInit() override;
    /// 注入 game 自己的逻辑 Worker（框架标准扩展点）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic() override;

private:
    /// 按 group 配置 + 端口表算出同组 gate 的地址列表（etcd 发现就绪后可替换）。
    std::vector<std::string> GroupGatewayAddrs(int group) const;

    // 纯状态模块
    std::shared_ptr<gb::game::PlayerTable>  players_;
    std::shared_ptr<gb::game::GateSelector> selector_;
    // 业务编排
    std::shared_ptr<gb::game::GameLoginService> login_service_;
    // IO 适配层
    std::shared_ptr<gb::game::GameNatsHandlers> nats_handlers_;
    std::shared_ptr<gb::game::GameTcpHandlers>  tcp_handlers_;
    // 周期负载上报
    std::shared_ptr<gb::game::EtcdLoadReporter> load_reporter_;
};
