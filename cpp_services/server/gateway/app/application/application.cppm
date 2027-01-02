// ============================================================================
// gb.server.gateway.app : application — GatewayApp 服务入口
// ============================================================================
module;
#include <cstddef>
#include <memory>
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

export module gb.server.gateway.app : application;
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
import :worker_logic;
export {
// ============================================================================
// server/gateway/app/application/application.cppm — gate 服务进程
//
// 只负责「组装」：读配置 → 构造共享路由/链路与各分片状态/处理器 → 注入逻辑 Worker。
//
// 客户端消息链路：
//   client --TCP--> GatewayHandlers（按玩家 hash 落到所属分片 Worker）
//      -> SessionTable（本片玩家的本地热缓存；首包经 db.req（MT_Route_Get） 校验同组）
//      -> ForwardRouter（黑名单 → 按编号查清单 → 会话绑定）
//      -> GameLinkManager（同组 game 的 TCP 专线，跨片共享；链路表由 GameDiscovery
//         从 etcd /<cluster>/groups/<group>/game/ 发现并 watch 维护，不再读静态端口表）
//      -> NotifyOffline 的 route_del 按 DbDiscovery（/<cluster>/services/db/ 快照）选 owner，
//         定向发 db.req.<instance>；目录为空/未就绪回退 db.req
//   game --EchoMessage--> 按玩家 hash 回到所属分片的 PendingReplyTable
//      -> 校验回包来源 game 专线与绑定实例一致 -> 原客户端会话
//   mail/chat 段位 -> NatsManager 旁路
// ============================================================================



class GatewayApp : public ServerApp
{
public:
    GatewayApp(int argc, char* argv[]);
    ~GatewayApp() override = default;

protected:
    int OnServerInit() override;
    int OnCleanup() override;
    /// IO 线程：按会话索引找到所属分片 Worker，投递到该 Worker 线程做离线通知。
    void OnSessionClosed(const gb::SessionPtr& session) override;
    /// 注入 gate 自己的逻辑 Worker（框架标准扩展点，按 shard 分别创建）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    gb::gateway::HeartbeatPolicy Heartbeat() const;

    // 跨分片共享（只读 / 线程安全）
    std::shared_ptr<gb::gateway::ForwardRouter>   router_;
    std::shared_ptr<gb::gateway::GameLinkManager> links_;
    /// 同组 game 的 etcd 发现器（shard 0 Worker 启动，OnCleanup 取消 watch）
    std::shared_ptr<gb::gateway::GameDiscovery>   discovery_;
    /// 在线 db 的 etcd 发现器（shard 0 Worker 启动，OnCleanup 取消 watch；供 route.del 定向）
    std::shared_ptr<gb::gateway::DbDiscovery>     db_discovery_;
    /// 会话 -> 逻辑 Worker 索引（跨 IO 线程与分片 Worker 线程，内部加锁）
    std::shared_ptr<gb::gateway::SessionDirectory> directory_;
    // 每个逻辑 Worker 一片的会话/等待表/处理器
    gb::ShardSet<gb::gateway::GatewayShard>       shards_;
};
} // export
