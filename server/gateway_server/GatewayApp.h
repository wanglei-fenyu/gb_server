#pragma once
// ============================================================================
// server/gateway_server/GatewayApp.h — gate 服务进程
//
// 只负责「组装」：读配置 → 构造状态/路由/链路/处理器 → 注入逻辑 Worker。
//
// 客户端消息链路：
//   client --TCP--> GatewayHandlers
//      -> SessionTable（本地热玩家缓存；首包经 gb.player.route.get 校验同组）
//      -> ForwardRouter（黑名单 → 段位查表 → 会话绑定）
//      -> GameLinkManager（同组 game 的 TCP 专线）
//   game --EchoMessage--> PendingReplyTable -> 原客户端会话
//   mail/chat 段位 -> NatsManager 旁路
// ============================================================================
#include "GatewayWorkerLogic.h"
#include "app/server_app.h"

#include "game_link_manager.h"
#include "gateway_handlers.h"
#include "gateway_route.h"
#include "gateway_state.h"

#include <memory>
#include <string>
#include <vector>

class GatewayApp : public ServerApp
{
public:
    GatewayApp(int argc, char* argv[]);
    ~GatewayApp() override = default;

protected:
    int OnServerInit() override;
    /// 注入 gate 自己的逻辑 Worker（框架标准扩展点）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic() override;

private:
    /// 按 group 配置 + 端口表算出同组 game 的 TCP 地址列表。
    std::vector<gb::gateway::GameLink> GroupGameLinks(int group) const;
    gb::gateway::HeartbeatPolicy      Heartbeat() const;

    // 纯状态
    std::shared_ptr<gb::gateway::SessionTable>       sessions_;
    std::shared_ptr<gb::gateway::PendingReplyTable>  pending_;
    // 路由决策
    std::shared_ptr<gb::gateway::ForwardRouter>       router_;
    // IO 适配
    std::shared_ptr<gb::gateway::GameLinkManager>     links_;
    std::shared_ptr<gb::gateway::GatewayHandlers>     handlers_;
};
