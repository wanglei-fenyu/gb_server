// ============================================================================
// gb.server.game.app — 头文件合并模块（S8）
// 源：server/game_server/slice_resolver.h, server/game_server/game_nats_handlers.h, server/game_server/game_nats_client.h, server/game_server/game_tcp_handlers.h, server/game_server/game_shard.h, server/game_server/GameWorkerLogic.h, server/game_server/GameApp.h
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <functional>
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

export module gb.server.game.app;
export import gb.base.metrics;
export import gb.contracts;
export import gb.middleware.etcd;
export import gb.middleware.redis;
export import gb.net.io;
export import gb.runtime.app;
export import gb.runtime.worker;
export import gb.server.game.core;
export {
// ============================================================================
// server/game_server/slice_resolver.h — 片归属解析接口
//
// 纯业务编排（GameTcpHandlers）只依赖本接口；具体经 db.req / slice.resolve
// 让 db 读写 Redis <cluster>:slices 的实现放在 game_nats_client（NatsSliceResolver）。
// 不做本地快照、不订 pub/sub：每次进入场景现查一次权威归属。
// ============================================================================


namespace gb::game
{

class ISliceResolver
{
public:
    /// code=0 成功并填 route；失败时 message 为原因。
    using Done = std::function<void(int code, const SliceRoute& route,
                                    const std::string& message)>;
    virtual ~ISliceResolver() = default;

    /// 解析片归属：已登记返回 Redis 权威记录；未登记时以 target 首次登记。
    virtual void Resolve(uint64_t slice_id, const SceneCandidate& target, uint64_t epoch,
                         Done done) = 0;
};

} // namespace gb::game

// ============================================================================
// server/game_server/game_nats_handlers.h — game 侧 NATS 订阅适配层（薄）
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

// ============================================================================
// server/game_server/game_nats_client.h — game 对外的 NATS 客户端适配层
//
// 实现 game_login_service 的两个抽象接口，把「纯业务编排」与「NATS 收发」
// 隔开：业务层不知道 subject / Meta / protobuf 序列化，本层不知道登录规则。
// ============================================================================


namespace gb::game
{

/// 把 etcd 服务目录里的同组 gateway 转成登录可用的地址列表（实时快照）。
class EtcdGatewayDirectory : public IGatewayDirectory
{
public:
    EtcdGatewayDirectory(int group, std::shared_ptr<gb::ServiceDirectory> directory)
        : group_(group), directory_(std::move(directory)) {}

    std::vector<std::string> GatewayAddrs() const override;

private:
    int                                   group_{0};
    std::shared_ptr<gb::ServiceDirectory> directory_;
};

/// 向 db 的 db.req（MT_Player_Load） 请求玩家数据。
class NatsPlayerLoader : public IPlayerLoader
{
public:
    void Load(uint64_t player_id, const std::string& username, Done done) override;
};

/// 向 db 的 db.req（MT_Route_Set） 写共享花名册。
class NatsRouteReporter : public IRouteReporter
{
public:
    explicit NatsRouteReporter(std::string game_subject)
        : game_subject_(std::move(game_subject)) {}
    void Report(const GamePlayer& player, Done done) override;

private:
    std::string game_subject_;
};

/// 经 db.req / MT_Slice_Resolve 让 db 解析（必要时首次登记）片归属。
class NatsSliceResolver : public ISliceResolver
{
public:
    void Resolve(uint64_t slice_id, const SceneCandidate& target, uint64_t epoch,
                 Done done) override;
};

/// 周期性把本实例负载写进 etcd（供 db 的 route.pick 挑最闲 game）。
/// load 为进程级玩家总数提供者（汇总所有分片）；只由其中一个分片 Worker 周期调用。
class EtcdLoadReporter
{
public:
    EtcdLoadReporter(gb::ServiceRegistry* registry,
                     std::function<std::size_t()> load, int capacity)
        : registry_(registry), load_(std::move(load)), capacity_(capacity) {}

    /// 返回是否成功；失败原因写 err（不影响主流程，只记日志）。
    bool Report(std::string& err);
    int  LastReported() const { return last_reported_; }

private:
    gb::ServiceRegistry*         registry_{nullptr};
    std::function<std::size_t()> load_;
    int                          capacity_{0};
    int                          last_reported_{-1};
};

} // namespace gb::game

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



namespace gb::game
{

class GameTcpHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<PlayerTable>            players;
        std::shared_ptr<gb::net::MessageCatalog> catalog;
        /// 片归属解析（经 db 查 Redis <cluster>:slices）与在线 scene 实例目录（etcd）。
        std::shared_ptr<ISliceResolver>          resolver;
        std::shared_ptr<gb::ServiceDirectory>    scenes;
        /// 玩家业务数据存储（MongoDB player_data）；未注入/未初始化时回错误。
        std::shared_ptr<IPlayerDataStore>        player_data;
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
    /// 进入场景片：按客户端带来的片 ID 查归属，返回托管该片的 scene KCP 地址。
    void OnEnterScene(const gb::Meta& meta, const gb::SessionPtr& session,
                      const EnterSceneReq& msg);
    /// 玩家业务数据：读 / 写 MongoDB player_data（按 player_id upsert）。
    void OnPlayerDataGet(const gb::Meta& meta, const gb::SessionPtr& session,
                         const PlayerDataGetReq& msg);
    void OnPlayerDataSet(const gb::Meta& meta, const gb::SessionPtr& session,
                         const PlayerDataSetReq& msg);

    Deps deps_;
    gb::metrics::GameMetrics metrics_;
};

} // namespace gb::game

// ============================================================================
// server/game_server/game_shard.h — game 单个逻辑 Worker 的分片状态
//
// 每个逻辑 Worker 独占一片：玩家表、gate 选择器、登录编排与 NATS/TCP 适配层
// 只由所属分片线程访问（登录请求与玩家 TCP 消息都按 player_id % N 落同一片）。
// ============================================================================


namespace gb::game
{

struct GameShard
{
    std::shared_ptr<PlayerTable>      players;
    std::shared_ptr<GateSelector>     selector;
    std::shared_ptr<GameLoginService> login_service;
    std::shared_ptr<GameNatsHandlers> nats_handlers;
    std::shared_ptr<GameTcpHandlers>  tcp_handlers;
};

} // namespace gb::game

// ============================================================================
// server/game_server/GameWorkerLogic.h — game 的逻辑 Worker（只做生命周期编排）
//
// 多逻辑 Worker：每个 shard 对应一个 Worker，持有自己那片的 GameShard；
// 玩家登录请求与 TCP 消息按 player_id 落到同一分片。负载上报只由 shard 0
// 的 Worker 周期执行（汇总全部分片玩家数）。
// ============================================================================


class GameWorkerLogic : public gb::IWorkerLogic
{
public:
    struct Deps
    {
        /// App 成员 shards_ 的地址：CreateWorkerLogic() 早于 OnServerInit()，
        /// 片状态在 OnStartup() 时才解析。
        const gb::ShardSet<gb::game::GameShard>*        shards{nullptr};
        size_t                                          shard_index{0};
        const std::shared_ptr<gb::game::EtcdLoadReporter>* load{nullptr};
        /// App 成员 gate_directory_ 的地址；仅 shard 0 在 OnStartup 启动发现。
        const std::shared_ptr<gb::ServiceDirectory>*      discovery{nullptr};
        /// 在线 scene 实例目录（shard 0 启动 watch，跨分片只读快照）与片归属解析器
        const std::shared_ptr<gb::ServiceDirectory>*      scenes{nullptr};
        const std::shared_ptr<gb::game::ISliceResolver>*  resolver{nullptr};
        int                                                report_interval_sec{5};
    };

    explicit GameWorkerLogic(Deps deps) : deps_(std::move(deps)) {}

    int OnStartup() override;
    int OnUpdate(float elapsed) override;
    int OnTick(float elapsed) override;
    int OnCleanup() override;

private:
    Deps                                 deps_;
    std::shared_ptr<gb::game::GameShard> shard_;
    float                                since_report_{0.0f};
};

// ============================================================================
// server/game_server/GameApp.h — game 服务进程
//
// 只负责「组装」：读配置 → 构造各分片模块与进程级负载上报 → 注入逻辑 Worker。
// 不含业务规则，规则在 game_login_service / game_state / game_*_handlers。
//
// 一次登录的模块链路（按 player_id % N 落到同一分片）：
//   login(Go) --NATS game.<g>.<i>.player.login--> 分片 GameNatsHandlers
//      -> GameLoginService
//         -> NatsPlayerLoader   (db.req / MT_Player_Load)
//         -> PlayerTable         (本分片玩家)
//         -> GateSelector        (同组 gate)
//         -> NatsRouteReporter   (db.req / MT_Route_Set，db 写花名册)
//   gate --TCP 专线--> 分片 GameTcpHandlers -> EchoMessage 原路回包
//   shard 0 GameWorkerLogic.OnTick -> EtcdLoadReporter (汇总全部分片负载给 route.pick)
// ============================================================================



class GameApp : public ServerApp
{
public:
    GameApp(int argc, char* argv[]);
    ~GameApp() override = default;

protected:
    int OnServerInit() override;
    int OnCleanup() override;
    /// 注入 game 自己的逻辑 Worker（框架标准扩展点，按 shard 分别创建）
    std::shared_ptr<gb::IWorkerLogic> CreateWorkerLogic(size_t shard_index,
                                                       size_t shard_count) override;

private:
    // 每个逻辑 Worker 一片的玩家状态与适配层
    gb::ShardSet<gb::game::GameShard> shards_;
    // 周期负载上报（汇总所有分片，只由 shard 0 的 Worker 触发）
    std::shared_ptr<gb::game::EtcdLoadReporter> load_reporter_;
    /// 同组 gateway 的 etcd 发现目录（shard 0 Worker 启动 watch，登录时实时读取）
    std::shared_ptr<gb::ServiceDirectory>      gate_directory_;
    /// 在线 scene 实例目录 /<cluster>/services/scene/（读 kcp_addr 选片候选）
    std::shared_ptr<gb::ServiceDirectory>      scene_directory_;
    /// 片归属解析（经 db 查 Redis <cluster>:slices，不做本地快照 / 不订 pub/sub）
    std::shared_ptr<gb::game::ISliceResolver>  slice_resolver_;
};
} // export
