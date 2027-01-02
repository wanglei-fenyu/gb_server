// ============================================================================
// gb.server.game.core : login — 玩家加载/登录请求应答结构与 GameLoginService
// ============================================================================
module;
#include <cstdint>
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

export module gb.server.game.core : login;
import gb.middleware.etcd;
import :state;
export {
// ============================================================================
// server/game/core/login/login.cppm — 玩家登录编排（纯业务，无 IO / 无 protobuf）
//
// 一次登录要串起 4 件事：校验 → 向 db 加载数据 → 写入本实例玩家表 →
// 选同组 gate 并写花名册。这里只做编排与规则判定，所有外部能力通过
// 抽象接口注入，因此单测可用 fake 覆盖成功与每条失败分支，不需要 NATS/Redis。
//
// 规则（对应整体方案）：
//   * group / game_instance 由本实例注入，绝不采信请求里的值（防跨组伪造）
//   * 玩家数据只存在一台 game 的内存里（PlayerTable）
//   * 花名册由 db 写成功后才算登录完成，失败要回滚玩家表；回滚只删本次 epoch，
//     若期间已被新 epoch 顶号则跳过回滚并按 stale 失败返回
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
} // export
