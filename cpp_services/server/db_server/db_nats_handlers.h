#include "gb_base_prelude.h"
import gb.net.io;

#pragma once
// ============================================================================
// server/db_server/db_nats_handlers.h — db 侧 NATS 订阅适配层（薄）
//
// 只做：解码 proto → 调业务模块 → 组 ReplyMeta → 回包。
// 业务逻辑全在 AuthService / RouteStore / PlayerPicker 里，本层不含分支规则。
// ============================================================================
#include "auth_service.h"
#include "group_ring.h"
#include "route_store.h"
#include "scene_store.h"

#include "middleware/etcd/service_directory.h"
#include "middleware/nats/nats_manager.h"
#include "player_picker.h"
#include "contracts/runtime_config.h"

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
        /// 片归属表（gb:slices）与玩家场景位置（player_scene:<player_id>）
        std::shared_ptr<SceneStore>   scenes;
        /// 选组环：每次 route.pick 先 Sync 在线 game 权重再挑组
        std::shared_ptr<DynamicGroupRing> ring;
        std::shared_ptr<config::RuntimeConfig> runtime;
        /// etcd 服务目录（/gb/services/，shard 0 驱动、跨线程读；game 过滤后作路由候选）
        std::shared_ptr<gb::ServiceDirectory> games;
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
    void OnSliceResolve(const gb::Meta& meta, const std::vector<uint8_t>& data,
                        const std::string& reply_to);
    void OnScenePresenceGet(const gb::Meta& meta, const std::vector<uint8_t>& data,
                            const std::string& reply_to);
    void OnScenePresenceBind(const gb::Meta& meta, const std::vector<uint8_t>& data,
                             const std::string& reply_to);
    void OnScenePresenceUnbind(const gb::Meta& meta, const std::vector<uint8_t>& data,
                               const std::string& reply_to);

    /// 从 etcd game 目录快照构造候选节点（实例上下线、负载变化实时生效）。
    /// exclude_instance > 0 时排除该实例（路由失效重选，避免再次选中刚失败的节点）。
    std::vector<gb::GameNode> CandidateNodes(int exclude_instance = 0) const;

    static gb::Meta ResponseMeta(const gb::Meta& req);
    static bool Parse(const std::vector<uint8_t>& data, google::protobuf::Message& msg);
    void Reply(const std::string& reply_to, const gb::Meta& req,
               const google::protobuf::Message& msg);

    Deps deps_;
};

} // namespace gb::db
