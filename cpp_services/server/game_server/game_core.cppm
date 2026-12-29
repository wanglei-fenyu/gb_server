// ============================================================================
// gb.server.game.core — 头文件合并模块（S8）
// 源：server/game_server/game_state.h, server/game_server/game_login_service.h, server/game_server/game_protocol.h, server/game_server/game_player_data.h
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <functional>
#include <memory>
class PlayerLoginReq;
class PlayerLoginResp;
class PlayerLoadResp;
class ClientMessage;
class EchoMessage;
class RouteRequest;

export module gb.server.game.core;
export import gb.middleware.etcd;
export {
// ============================================================================
// server/game_server/game_state.h — game 服务的两块纯逻辑状态
//   PlayerTable：本实例持有的玩家（玩家数据只存在一台 game 的内存里）
//   GateSelector：从同组 gate 列表里轮询选一个地址
// 均无 IO 依赖，可独立单测。
// ============================================================================

namespace gb::game
{

struct GamePlayer
{
    uint64_t    player_id{0};
    std::string username;
    int         level{1};
    int64_t     exp{0};
    uint64_t    epoch{0};
    int         group{0};
    int         game_instance{0};
    std::string gate_addr;
};

class PlayerTable
{
public:
    /// 加入/覆盖玩家；拒绝旧 epoch，避免顶号后旧消息复活玩家。
    bool        Add(const GamePlayer& p, std::string& err);
    bool        Remove(uint64_t player_id);
    const GamePlayer* Find(uint64_t player_id) const;
    /// 消息是否来自本实例已加载的玩家（TCP 专线入口守卫）。
    bool        IsBound(uint64_t player_id) const { return Find(player_id) != nullptr; }
    /// 原子计数：允许负载汇总线程（仅读）跨分片读取，不需要锁。
    std::size_t Size() const { return size_.load(std::memory_order_relaxed); }
    void        Clear();

private:
    std::map<uint64_t, GamePlayer> players_;
    std::atomic<std::size_t>       size_{0};
};

/// 玩家离线移除结果（供 handler 记指标与日志）。
enum class OfflineOutcome
{
    Removed,    ///< 已在本片玩家表中并移除
    NotFound,   ///< 玩家不在此分片（可能已清理）
    StaleEpoch  ///< epoch 比当前玩家旧（顶号后旧连接的离线通知），忽略
};

/// 断线通知统一入口：校验 epoch 后把玩家移出 PlayerTable。
/// epoch == 0 表示通知方未携带 epoch，不做 epoch 比较。
OfflineOutcome RemovePlayerOnOffline(PlayerTable& players, uint64_t player_id, uint64_t epoch);

class GateSelector
{
public:
    /// 同组 gate 里轮询选一个；列表为空返回空串。
    std::string Select(const std::vector<std::string>& gates) const;
    std::size_t Cursor() const { return cursor_; }

private:
    mutable std::size_t cursor_{0};
};

} // namespace gb::game

// ============================================================================
// server/game_server/game_login_service.h — 玩家登录编排（纯业务，无 IO / 无 protobuf）
//
// 一次登录要串起 4 件事：校验 → 向 db 加载数据 → 写入本实例玩家表 →
// 选同组 gate 并写花名册。这里只做编排与规则判定，所有外部能力通过
// 抽象接口注入，因此单测可用 fake 覆盖成功与每条失败分支，不需要 NATS/Redis。
//
// 规则（对应整体方案）：
//   * group / game_instance 由本实例注入，绝不采信请求里的值（防跨组伪造）
//   * 玩家数据只存在一台 game 的内存里（PlayerTable）
//   * 花名册由 db 写成功后才算登录完成，失败要回滚玩家表
//   * epoch 由选址方（db 的 route.pick）签发，旧 epoch 一律拒绝（顶号保护）
// ============================================================================


namespace gb::game
{

/// db 加载回来的玩家数据（纯结构，与 protobuf 解耦）。
struct PlayerLoadData
{
    uint64_t    player_id{0};
    std::string username;
    int         level{1};
    int64_t     exp{0};
};

struct LoginRequest
{
    uint64_t    player_id{0};
    std::string username;
    std::string token;
    uint64_t    epoch{0};
};

struct LoginReply
{
    int         code{0};
    std::string message;
    uint64_t    player_id{0};
    std::string gate_addr;
    int         group{0};
    int         game_instance{0};
    uint64_t    epoch{0};
};

/// 登录错误码（NATS 响应与日志共用）。
enum LoginCode : int
{
    kLoginOk          = 0,
    kLoginBadRequest  = 1,
    kLoginNoGateway   = 2,
    kLoginLoadFailed  = 3,
    kLoginStaleEpoch  = 4,
    kLoginRouteFailed = 5,
};
const char* LoginCodeName(int code);

/// 抽象：向 db 加载玩家数据。
class IPlayerLoader
{
public:
    using Done = std::function<void(int code, const PlayerLoadData& data)>;
    virtual ~IPlayerLoader() = default;
    virtual void Load(uint64_t player_id, const std::string& username, Done done) = 0;
};

/// 抽象：把玩家落点写进共享花名册（Redis，经 db 的 route.set）。
class IRouteReporter
{
public:
    using Done = std::function<void(int code)>;
    virtual ~IRouteReporter() = default;
    virtual void Report(const GamePlayer& player, Done done) = 0;
};

/// 抽象：当前同组可用 gate 地址列表。登录时实时读取，gate 上下线动态生效。
class IGatewayDirectory
{
public:
    virtual ~IGatewayDirectory() = default;
    virtual std::vector<std::string> GatewayAddrs() const = 0;
};

struct LoginServiceDeps
{
    std::shared_ptr<PlayerTable>      players;
    std::shared_ptr<GateSelector>     selector;
    std::shared_ptr<IPlayerLoader>    loader;
    std::shared_ptr<IRouteReporter>   reporter;
    /// 同组 gate 地址目录（由 etcd 发现结果驱动，登录时动态读取）。
    std::shared_ptr<IGatewayDirectory> gates;
    int                               group{0};
    int                               game_instance{0};
};

class GameLoginService
{
public:
    using Done = std::function<void(const LoginReply&)>;

    explicit GameLoginService(LoginServiceDeps deps);
    /// 异步编排；done 一定会被调用恰好一次。
    void Login(const LoginRequest& req, Done done);

    const LoginServiceDeps& Deps() const { return deps_; }

private:
    static LoginReply Fail(int code);
    static LoginReply Ok(const GamePlayer& p);

    LoginServiceDeps deps_;
};

} // namespace gb::game

// ============================================================================
// server/game_server/game_protocol.h — game 服务的「协议视图」转换层（纯逻辑）
//
// 职责单一：线上 protobuf 消息 ↔ 业务纯结构 / 内存状态 / etcd 发现结果。
// 不含 NATS、不含 TCP、不含线程与全局单例，因此可被单测直接链接。
//
// 分层位置：
//   game_state       纯内存状态（PlayerTable / GateSelector）
//   game_login      业务编排（纯结构 + 依赖注入）
//   game_protocol    protobuf ↔ 纯结构（本文件）
//   *_handlers       IO 适配层（NATS / TCP，尽量薄）
// ============================================================================


// protobuf 生成类位于全局命名空间（见 cpp_services/protobuf/msg.pb.h），此处只做前向声明，
// 避免把重型生成头扩散到所有 include 方；实现文件与单测自行包含。

namespace gb::game
{

// ---- 登录协议 ↔ 纯结构 ----
LoginRequest     ToLoginRequest(const PlayerLoginReq& req);
void             FromLoginReply(PlayerLoginResp& resp, const LoginReply& reply);
PlayerLoadData   ToPlayerLoadData(const PlayerLoadResp& data);

// ---- 纯结构 → 内存状态 / 协议 ----
GamePlayer      BuildGamePlayer(const LoginRequest&  req,
                                int                 group,
                                int                 game_instance,
                                const std::string&  gate_addr,
                                const PlayerLoadData& data);
RouteRequest    BuildRouteRequest(const GamePlayer& p, const std::string& subject);
EchoMessage     BuildEcho(const ClientMessage& msg);

// ---- 发现结果 / subject ----
std::vector<std::string> GatewayAddrs(const std::vector<gb::ServiceInstance>& gateways);
std::string PlayerLoginSubject(int group, int instance);

} // namespace gb::game

// ============================================================================
// server/game_server/game_player_data.h — 玩家业务数据（MongoDB player_data）
//
// 数据落在 MongoDB 库 `<cluster>_game` 的 player_data 集合（集群隔离；配置里不写库名/集合名，
// 由业务代码定义）；文档以 player_id（十进制字符串，避免雪花 ID 超 int64
// 丢精度）为唯一索引，字段：player_id / level / exp / created_at / updated_at。
// 集合与索引在 game 启动时 EnsurePlayerDataSchema 创建（不存在则创建）。
// ============================================================================

namespace gb::game
{

inline constexpr const char* kPlayerDataCollection = "player_data";

/// 玩家数据所在 MongoDB 库名：`<cluster>_game`（由 GB_CLUSTER 派生）。
std::string PlayerDataDb();

struct PlayerData
{
    uint64_t player_id{0};
    int      level{1};
    int64_t  exp{0};
};

struct PlayerDataResult
{
    int         code{0};
    std::string message;
    bool        exists{false};
    int         level{0};
    int64_t     exp{0};
    bool        created{false}; // Save 时：true=本次新建文档
};

/// 玩家数据存储抽象（GameTcpHandlers 只依赖它，单测可注入 fake）。
class IPlayerDataStore
{
public:
    using Done = std::function<void(const PlayerDataResult&)>;
    virtual ~IPlayerDataStore() = default;

    /// 按 player_id 查文档；不存在返回 code=0、exists=false。
    virtual void Load(uint64_t player_id, Done done) = 0;

    /// 以 player_id 为条件 upsert（不存在则创建）。
    virtual void Save(uint64_t player_id, int level, int64_t exp, Done done) = 0;
};

/// 校验玩家数据字段（level 1..10000，exp >= 0）。
bool ValidatePlayerData(int level, int64_t exp, std::string& err);

/// 启动阶段调用（非 Worker 线程）：确保集合与 player_id 唯一索引存在。
/// 需 MongoManager 已初始化；失败返回 false 并填 err。
bool EnsurePlayerDataSchema(std::string& err);

/// MongoDB 实现（MongoManager AsyncFindOne / AsyncUpsert；回调在 op 线程执行，
/// 调用方负责投回发起 Worker）。
class MongoPlayerDataStore final : public IPlayerDataStore
{
public:
    void Load(uint64_t player_id, Done done) override;
    void Save(uint64_t player_id, int level, int64_t exp, Done done) override;
};

} // namespace gb::game
} // export
