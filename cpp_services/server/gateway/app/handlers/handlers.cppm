// ============================================================================
// gb.server.gateway.app : handlers — GatewayHandlers 消息转发与玩家数据代理
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <memory>
#include <functional>
#include <string>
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

export module gb.server.gateway.app : handlers;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.gateway.core;
import gb.base.proto_fwd;
import :link;
import :discovery;
export {
// ============================================================================
// server/gateway/app/handlers/handlers.cppm — gate 消息适配层（薄）
//
// 只做：注册监听 → 查会话/路由决策 → 交给 SessionTable / GameLinkManager /
//       NatsManager 执行。业务规则在 gateway_route / gateway_state 里。
//
// 心跳用 ListenOption 拿到 Meta（拿得到 user_unique_id 才能刷新会话活性），
// 回 pong 只做一次 Send，不查库、不查花名册，走最轻量路径。
// ============================================================================




namespace gb::gateway
{

class GatewayHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<SessionTable>     sessions;
        std::shared_ptr<PendingReplyTable> pending;
        std::shared_ptr<ForwardRouter>     router;
        std::shared_ptr<GameLinkManager>   links;
        std::shared_ptr<gb::net::MessageCatalog> catalog;
        HeartbeatPolicy                   heartbeat;
        int                               group{0};
        int                               gate_instance{0};
        size_t                            shard_index{0};
        /// 会话 -> 逻辑 Worker 索引（与本服务的 SessionTable 同步维护；IO 线程断线回调按它派发）。
        std::shared_ptr<SessionDirectory> directory;
        /// 在线 db 目录：NotifyOffline 发布 route.del 时按 player_id 选 owner 定向到 db.req.<instance>；
        /// 目录未就绪/为空时回退 db.req。只在 Worker 线程调用，内部读原子快照。
        std::shared_ptr<DbDiscovery> db_discovery;
    };

    explicit GatewayHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

    /// 纯函数：pong 回包与转发用 Meta，便于单测。
    static Pong BuildPong(const Ping& ping);
    static gb::Meta ForwardMeta(uint32_t type, uint64_t player_id, uint64_t sequence);

    /// 客户端 TCP 连接已关闭（由所属分片 Worker 线程调用）：从本片会话表取出该会话，
    /// 若仍是有效绑定则向同组 game（TCP 专线）与 scene（NATS 组广播）发出离线通知。
    void OnSessionClosed(const gb::SessionPtr& session);
    /// 心跳漏报 / idle 超时踢线后调用（会话已由调用方从 SessionTable 移除）。
    void NotifyOffline(const ClientSession& cs, const std::string& reason);
    /// 周期复核已绑定会话的 token 是否仍有效（顶号/过期/登出后旧连接会被踢掉）。
    /// 只在所属分片 Worker 线程调用；复核失败（明确 invalid）时关闭连接，由断线清理路径发离线通知。
    void RevalidateSessions(int64_t now_ms);

private:
    void OnPing(const gb::SessionPtr& session, const gb::Meta& meta, const Ping& ping);
    void OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session, ClientMessage msg);
    void OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session, EnterSceneReq msg);
    void OnPlayerDataGet(const gb::Meta& meta, const gb::SessionPtr& session,
                         PlayerDataGetReq msg);
    void OnPlayerDataSet(const gb::Meta& meta, const gb::SessionPtr& session,
                         PlayerDataSetReq msg);
    template <typename Msg>
    void ForwardToGame(uint32_t type, const gb::SessionPtr& session, Msg msg,
                       const ClientSession& bound);

    /// 纯中转回包（game→client）：不构造业务 proto，按 Meta 的 (user_unique_id, sequence)
    /// 匹配等待表；校验来源专线与未压缩帧后，把原始 body 字节原样下发给客户端。
    void ForwardGameReplyRaw(uint32_t type, const gb::Meta& meta,
                             const gb::SessionPtr& from_game,
                             const gb::ReadBufferPtr& buffer, int64_t data_size);
    /// 纯中转旁路（client→NATS，mail/chat）：会话已绑定即放行，未压缩 body 原样交给 NATS。
    void ForwardNatsRaw(uint32_t type, const gb::Meta& meta,
                        const gb::SessionPtr& session,
                        const gb::ReadBufferPtr& buffer, int64_t data_size);

    /// 首包未绑定：先向 db 校验 token 归属（session_verify），再查花名册确认本组后绑定并转发。
    void QueryRouteAndBind(uint64_t player_id, const gb::SessionPtr& session,
                           std::string token, ClientMessage msg);
    /// 与 QueryRouteAndBind 同一套首包绑定流程（含 token 校验），绑定成功后回调交给具体消息的转发逻辑。
    /// 等待 db 回包期间会话可能已关闭或已被更新 epoch 的登录顶替：回调入口先查会话状态，
    /// 提交绑定前/后再次校验并比较 epoch，过期/已关闭的回调不绑定、不踢当前连接。
    void QueryRouteAndBindFor(uint64_t player_id, const gb::SessionPtr& session,
                              std::string token, uint64_t sequence,
                              std::function<void(const ClientSession&)> on_bound);
    /// 已绑定会话的鉴权：连接必须是该玩家的当前绑定会话，且 token 与绑定一致。
    bool IsSessionAuthorized(const gb::SessionPtr& session, const ClientSession& bound,
                             const std::string& token);
    /// 已绑定：路由决策 → 同组校验 → 登记等待表 → 走 TCP 专线。
    void Forward(const gb::SessionPtr& session, ClientMessage msg,
                 const ClientSession& bound);
    void ForwardEnterScene(const gb::SessionPtr& session, EnterSceneReq msg,
                           const ClientSession& bound);
    void Drop(const std::string& reason, uint64_t player_id);

    Deps deps_;
    gb::metrics::GatewayMetrics metrics_;
};

} // namespace gb::gateway
} // export
