// ============================================================================
// gb.server.game.app : adapters — Etcd/Nats 适配器（网关目录、加载、路由上报、切片解析）
// ============================================================================
module;
#include <chrono>
#include <cstddef>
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

export module gb.server.game.app : adapters;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
import :types;
export {
// ============================================================================
// server/game/app/adapters/adapters.cppm — game 对外的 NATS 客户端适配层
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

/// 通过 NATS 发送一次 route.set（subject/超时/重试由 SendRouteSet 决定）。
class NatsRouteSetSender : public IRouteSetSender
{
public:
    void Send(const std::string&           subject,
              uint64_t                     player_id,
              const std::vector<uint8_t>&  payload,
              std::chrono::milliseconds    timeout,
              Done                         done) override;
};

/// 向 db 写共享花名册（MT_Route_Set）：按 db 目录与 RankDbOwners 定向到 owner，
/// 目录为空时回退任意实例 db.req；传输失败在剩余候选间重试。
class NatsRouteReporter : public IRouteReporter
{
public:
    NatsRouteReporter(std::string game_subject,
                      std::shared_ptr<gb::ServiceDirectory> db_directory)
        : game_subject_(std::move(game_subject)),
          sender_(std::make_shared<NatsRouteSetSender>()),
          db_directory_(std::move(db_directory)) {}
    void Report(const GamePlayer& player, Done done) override;

private:
    std::string                           game_subject_;
    std::shared_ptr<IRouteSetSender>      sender_;
    /// 在线 db 实例目录：与 App 共享同一对象（App 负责启动/停止），Report 时读快照。
    std::shared_ptr<gb::ServiceDirectory> db_directory_;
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
} // export
