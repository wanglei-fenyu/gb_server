#pragma once
// ============================================================================
// server/game_server/game_nats_client.h — game 对外的 NATS 客户端适配层
//
// 实现 game_login_service 的两个抽象接口，把「纯业务编排」与「NATS 收发」
// 隔开：业务层不知道 subject / Meta / protobuf 序列化，本层不知道登录规则。
// ============================================================================
#include "game_login_service.h"
#include "middleware/etcd/service_registry.h"

#include <memory>
#include <string>

namespace gb::game
{

/// 向 db 的 gb.player.load 请求玩家数据。
class NatsPlayerLoader : public IPlayerLoader
{
public:
    void Load(uint64_t player_id, const std::string& username, Done done) override;
};

/// 向 db 的 gb.player.route.set 写共享花名册。
class NatsRouteReporter : public IRouteReporter
{
public:
    explicit NatsRouteReporter(std::string game_subject)
        : game_subject_(std::move(game_subject)) {}
    void Report(const GamePlayer& player, Done done) override;

private:
    std::string game_subject_;
};

/// 周期性把本实例负载写进 etcd（供 db 的 route.pick 挑最闲 game）。
class EtcdLoadReporter
{
public:
    EtcdLoadReporter(gb::ServiceRegistry* registry,
                     std::shared_ptr<PlayerTable> players, int capacity)
        : registry_(registry), players_(std::move(players)), capacity_(capacity) {}

    /// 返回是否成功；失败原因写 err（不影响主流程，只记日志）。
    bool Report(std::string& err);
    int  LastReported() const { return last_reported_; }

private:
    gb::ServiceRegistry*       registry_{nullptr};
    std::shared_ptr<PlayerTable> players_;
    int                        capacity_{0};
    int                        last_reported_{-1};
};

} // namespace gb::game
