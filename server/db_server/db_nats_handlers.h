#pragma once
// ============================================================================
// server/db_server/db_nats_handlers.h — db 侧 NATS 订阅适配层（薄）
//
// 只做：解码 proto → 调业务模块 → 组 ReplyMeta → 回包。
// 业务逻辑全在 AuthService / RouteStore / PlayerPicker 里，本层不含分支规则。
// ============================================================================
#include "auth_service.h"
#include "route_store.h"

#include "middleware/nats/nats_manager.h"
#include "misc/player_picker.h"
#include "misc/runtime_config.h"
#include "network/io/message_meta.h"

#include <google/protobuf/message.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gb::db
{

class DbNatsHandlers
{
public:
    struct Deps
    {
        std::shared_ptr<AuthService>  auth;
        std::shared_ptr<RouteStore>   routes;
        std::shared_ptr<RouteTable>   table;
        std::shared_ptr<PlayerPicker> picker;
        std::shared_ptr<config::RuntimeConfig> runtime;
    };

    explicit DbNatsHandlers(Deps deps) : deps_(std::move(deps)) {}

    /// 在逻辑 Worker 的 OnStartup 中调用（早于 NetworkManager::Freeze）。
    void Register();

private:
    void OnRegister(const gb::Meta& meta, const std::vector<uint8_t>& data,
                    const std::string& reply_to);
    void OnLogin(const gb::Meta& meta, const std::vector<uint8_t>& data,
                 const std::string& reply_to);
    void OnPlayerLoad(const gb::Meta& meta, const std::vector<uint8_t>& data,
                      const std::string& reply_to);
    void OnRouteGet(const gb::Meta& meta, const std::vector<uint8_t>& data,
                    const std::string& reply_to);
    void OnRouteSet(const gb::Meta& meta, const std::vector<uint8_t>& data,
                    const std::string& reply_to);
    void OnRouteDel(const gb::Meta& meta, const std::vector<uint8_t>& data,
                    const std::string& reply_to);
    void OnRoutePick(const gb::Meta& meta, const std::vector<uint8_t>& data,
                     const std::string& reply_to);

    /// 按 group 配置构造 game 候选节点（后续接入 etcd 负载缓存可替换）。
    /// exclude_instance > 0 时排除该实例（路由失效重选，避免再次选中刚失败的节点）。
    std::vector<gb::GameNode> CandidateNodes(int exclude_instance = 0) const;

    static gb::Meta ResponseMeta(const gb::Meta& req);
    static bool Parse(const std::vector<uint8_t>& data, google::protobuf::Message& msg);
    void Reply(const std::string& reply_to, const gb::Meta& req,
               const google::protobuf::Message& msg);

    Deps deps_;
};

} // namespace gb::db
