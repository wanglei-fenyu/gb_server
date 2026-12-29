// ============================================================================
// gb.server.gateway.app — 头文件合并模块（S8）
// 源：server/gateway_server/game_link_manager.h, server/gateway_server/gateway_handlers.h, server/gateway_server/gateway_shard.h, server/gateway_server/game_discovery.h, server/gateway_server/GatewayWorkerLogic.h, server/gateway_server/GatewayApp.h
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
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

export module gb.server.gateway.app;
export import gb.base.metrics;
export import gb.contracts;
export import gb.middleware.etcd;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.gateway.core;
export import gb.base.proto_fwd;
export {
// ============================================================================
// server/gateway_server/game_link_manager.h — gate → 同组 game 的 TCP 专线管理
//
// 链路表不读静态端口表：由 GameDiscovery 从 etcd 发现同组 game 实例并 watch
// 变化（/<cluster>/groups/<group>/game/<instance> → ServiceInstance JSON 的 tcp_addr），
// 调 Sync() 动态增删 / 地址变化重连；一条 gate 只连同组的 game 实例（跨组拒绝）。
// 复用现有 gb::Client + NetworkManager 派发：game 的回包走和客户端消息
// 同一套 Listen/Dispatch，避免另起一套协议栈。
// ============================================================================


namespace gb::gateway
{

class GameLinkManager
{
public:
    explicit GameLinkManager(int group) : group_(group) {}

    /// 创建 gb::Client 并挂到 NetworkManager（此时还没有 game 链路，等发现结果 Sync）。
    void Start();
    void Stop();

    bool Has(int game_instance) const;
    bool Send(int game_instance, const gb::Meta& meta,
              const google::protobuf::Message& msg);
    /// 按收到回包的专线会话反查所属 game 实例；不在链路表中返回 0。
    /// 用于校验回包确实来自该玩家绑定的 game，防止串线错投。
    int  InstanceOfSession(const gb::SessionPtr& session) const;

    /// 用 etcd 发现结果同步链路表：新增 Connect、地址变化重连、消失断开。
    /// 只由发现回调所在线程调用（当前是 shard 0 Worker）；内部加锁，
    /// 其他分片线程的 Send / Has 可并发调用。
    void Sync(const std::vector<gb::ServiceInstance>& games);

    std::size_t LinkCount() const;
    int         Group() const { return group_; }
    /// 连接键：把 group / instance 编进 uint64，避免不同组实例号撞车。
    static uint64_t KeyOf(int group, int instance);

private:
    int                         group_{0};
    mutable std::mutex          mutex_;
    std::vector<GameLink>       links_;
    std::unique_ptr<gb::Client> client_;
};

} // namespace gb::gateway

// ============================================================================
// server/gateway_server/gateway_handlers.h — gate 消息适配层（薄）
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

private:
    void OnPing(const gb::SessionPtr& session, const gb::Meta& meta, const Ping& ping);
    void OnClientMessage(const gb::Meta& meta, const gb::SessionPtr& session, ClientMessage msg);
    void OnGameEcho(const gb::Meta& meta, const gb::SessionPtr& from_game, EchoMessage echo);
    void OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session, EnterSceneReq msg);
    void OnGameEnterSceneResp(const gb::Meta& meta, const gb::SessionPtr& from_game,
                              EnterSceneResp resp);
    void OnPlayerDataGet(const gb::Meta& meta, const gb::SessionPtr& session,
                         PlayerDataGetReq msg);
    void OnGamePlayerDataGetResp(const gb::Meta& meta, const gb::SessionPtr& from_game,
                                 PlayerDataGetResp resp);
    void OnPlayerDataSet(const gb::Meta& meta, const gb::SessionPtr& session,
                         PlayerDataSetReq msg);
    void OnGamePlayerDataSetResp(const gb::Meta& meta, const gb::SessionPtr& from_game,
                                 PlayerDataSetResp resp);
    template <typename Msg>
    void ForwardToGame(uint32_t type, const gb::SessionPtr& session, Msg msg,
                       const ClientSession& bound);
    template <typename Resp>
    void SendGameReply(uint32_t type, const gb::Meta& meta,
                       const gb::SessionPtr& from_game, Resp resp);
    void OnMailSend(const gb::SessionPtr& session, MailSend msg);
    void OnChatMessage(const gb::SessionPtr& session, ChatMessage msg);

    /// 首包未绑定：向 db 查花名册，确认玩家落在本组后才绑定并转发。
    void QueryRouteAndBind(uint64_t player_id, const gb::SessionPtr& session,
                           ClientMessage msg);
    /// 与 QueryRouteAndBind 同一套首包绑定流程，绑定成功后回调交给具体消息的转发逻辑。
    void QueryRouteAndBindFor(uint64_t player_id, const gb::SessionPtr& session,
                              uint64_t sequence,
                              std::function<void(const ClientSession&)> on_bound);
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

// ============================================================================
// server/gateway_server/gateway_shard.h — gate 单个逻辑 Worker 的分片状态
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

// ============================================================================
// server/gateway_server/game_discovery.h — etcd 发现同组 game 并同步链路表
//
// 数据来源：每个 game 启动时由 ServerApp::BootstrapServices 注册到 etcd 的组键
//   /<cluster>/groups/<group>/game/<instance> → ServiceInstance JSON（tcp_addr 为业务端口）
// 流程：Start() 先 watch 前缀，再 ls 一次补齐存量实例（保证不漏事件），
// 之后 PUT / DELETE 增量都经过 RegistryCache 合入，再 Sync 到 GameLinkManager。
// 线程模型：Start / Stop 与所有回调必须在同一 Worker 线程（gateway shard 0），
// cache_ 无锁；链路表本身另加锁，供其他分片的 Send / Has 并发读。
// ============================================================================


namespace gb::gateway
{

class GameDiscovery
{
public:
    GameDiscovery(int group, std::shared_ptr<GameLinkManager> links)
        : group_(group), links_(std::move(links))
    {
    }
    ~GameDiscovery() { Stop(); }

    /// 建立 watch 并拉取一次全量列表；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch（清理阶段在主线程调用安全）；幂等。
    void Stop();

    int         Group() const { return group_; }
    std::string Prefix() const;
    /// 将当前缓存的 game 列表同步到链路表；定时巡检也调用它补连意外断开的专线。
    /// 必须在 shard 0 Worker 线程调用。
    void Sync();

private:
    void OnListed(int ec, std::vector<std::string> keys);
    void OnValue(const std::string& key, int ec, std::string value);
    void OnWatch(int64_t watch_id, int ec,
                 const std::vector<gb::EtcdWatchEvent>& events);

    int                              group_{0};
    std::shared_ptr<GameLinkManager> links_;
    gb::RegistryCache                cache_;
    int64_t                          watch_id_{-1};
    bool                             started_{false};
};

} // namespace gb::gateway

// ============================================================================
// server/gateway_server/GatewayWorkerLogic.h — gate 的逻辑 Worker（生命周期编排）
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

    Deps                                      deps_;
    std::shared_ptr<gb::gateway::GatewayShard> shard_;
    float                                     since_maintain_{0.0f};
    float                                     since_links_check_{0.0f};
};

// ============================================================================
// server/gateway_server/GatewayApp.h — gate 服务进程
//
// 只负责「组装」：读配置 → 构造共享路由/链路与各分片状态/处理器 → 注入逻辑 Worker。
//
// 客户端消息链路：
//   client --TCP--> GatewayHandlers（按玩家 hash 落到所属分片 Worker）
//      -> SessionTable（本片玩家的本地热缓存；首包经 db.req（MT_Route_Get） 校验同组）
//      -> ForwardRouter（黑名单 → 按编号查清单 → 会话绑定）
//      -> GameLinkManager（同组 game 的 TCP 专线，跨片共享；链路表由 GameDiscovery
//         从 etcd /<cluster>/groups/<group>/game/ 发现并 watch 维护，不再读静态端口表）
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
    /// 会话 -> 逻辑 Worker 索引（跨 IO 线程与分片 Worker 线程，内部加锁）
    std::shared_ptr<gb::gateway::SessionDirectory> directory_;
    // 每个逻辑 Worker 一片的会话/等待表/处理器
    gb::ShardSet<gb::gateway::GatewayShard>       shards_;
};
} // export
