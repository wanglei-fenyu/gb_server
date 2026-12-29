// ============================================================================
// gb.server.gateway.app : shard — GatewayShard 分片状态
// ============================================================================
module;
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

export module gb.server.gateway.app : shard;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
import gb.base.proto_fwd;
import :handlers;
export {
// ============================================================================
// server/gateway/app/shard/gateway_app-shard.cppm — gate 单个逻辑 Worker 的分片状态
//
// 每个逻辑 Worker 独占一片：会话表、等待回包表与消息处理器只由所属分片
// 线程访问（同玩家按 user_unique_id % N 固定落到同一片）。
// 跨片共享的是只读路由配置（ForwardRouter）与同组 game 的 TCP 专线
// （GameLinkManager，连接由 IO 线程收发，Send 线程安全）。
// ============================================================================


namespace gb::gateway
{

struct GatewayShard
{
    std::shared_ptr<SessionTable>      sessions;
    std::shared_ptr<PendingReplyTable> pending;
    std::shared_ptr<GatewayHandlers>   handlers;
};

} // namespace gb::gateway
} // export
