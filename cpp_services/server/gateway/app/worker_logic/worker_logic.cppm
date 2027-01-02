// ============================================================================
// gb.server.gateway.app : worker_logic — GatewayWorkerLogic 分片逻辑
// ============================================================================
module;
#include <cstddef>
#include <memory>
#include <utility>
class Ping;
class Pong;
class ClientMessage;
class EchoMessage;
class MailSend;
class ChatMessage;
class EnterSceneReq;
class EnterSceneResp;
class PlayerDataGetReq;
class PlayerDataGetResp;
class PlayerDataSetReq;
class PlayerDataSetResp;

export module gb.server.gateway.app : worker_logic;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
import gb.base.proto_fwd;
import :link;
import :handlers;
import :shard;
import :discovery;
export {
// ============================================================================
// server/gateway/app/worker_logic/worker_logic.cppm — gate 的逻辑 Worker（生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 GatewayShard
// （会话表 / 等待表 / 处理器），同玩家的消息固定落到同一片。
// ============================================================================


class GatewayWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::gateway::GatewayShard>* shards{nullptr};
        size_t                                          shard_index{0};
        gb::gateway::HeartbeatPolicy                    heartbeat;
        /// App 成员 discovery_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 发现器在 OnStartup() 时（仅 shard 0）启动。
        const std::shared_ptr<gb::gateway::GameDiscovery>* discovery{nullptr};
        /// App 成员 db_discovery_ 的地址；同样在 OnStartup() 时（仅 shard 0）启动与重试。
        const std::shared_ptr<gb::gateway::DbDiscovery>* db_discovery{nullptr};
    };

    explicit GatewayWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    /// 每秒一次的会话维护：漏报 / idle 超时 / 等待表过期（仅本分片），
    /// 并在 shard 0 定期巡检 game 专线，补连意外断开的连接。
    void Maintain(float elapsed);
    /// shard 0 启动 game 发现；启动早期 etcd 可能尚未连接，失败时在 OnUpdate 重试。
    bool EnsureDiscoveryStarted();
    /// shard 0 启动 db 发现（route.del 定向 owner 用）；同样在 OnUpdate 重试直到 etcd 就绪。
    bool EnsureDbDiscoveryStarted();

    Deps                                      deps_;
    std::shared_ptr<gb::gateway::GatewayShard> shard_;
    float                                     since_maintain_{0.0f};
    float                                     since_links_check_{0.0f};
    bool                                      discovery_started_{false};
    bool                                      discovery_wait_logged_{false};
    int                                       discovery_retry_attempts_{0};
    bool                                      db_discovery_started_{false};
    bool                                      db_discovery_wait_logged_{false};
    int                                       db_discovery_retry_attempts_{0};
};
} // export
