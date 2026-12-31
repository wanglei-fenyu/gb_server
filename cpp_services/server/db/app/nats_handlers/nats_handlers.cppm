// ============================================================================
// gb.server.db.app : nats_handlers — DbNatsHandlers NATS 请求分发
// ============================================================================
module;
#include <utility>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

export module gb.server.db.app : nats_handlers;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.db.core;
import gb.base.proto_fwd;
export {
// ============================================================================
// server/db/app/nats_handlers/nats_handlers.cppm — db 侧 NATS 订阅适配层（薄）
//
// 只做：解码 proto → 调业务模块 → 组 ReplyMeta → 回包。
// 业务逻辑全在 AuthService / RouteStore / PlayerPicker 里，本层不含分支规则。
// ============================================================================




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
        /// 片归属表（<cluster>:slices）与玩家场景位置（<cluster>:player_scene:<player_id>）
        std::shared_ptr<SceneStore>   scenes;
        /// 选组环：每次 route.pick 先 Sync 在线 game 权重再挑组
        std::shared_ptr<DynamicGroupRing> ring;
        std::shared_ptr<config::RuntimeConfig> runtime;
        /// etcd 服务目录（/<cluster>/services/，shard 0 驱动、跨线程读；game 过滤后作路由候选）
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
    void OnSessionVerify(const gb::Meta& meta, const std::vector<uint8_t>& data,
                         const std::string& reply_to);
    void OnSessionActivate(const gb::Meta& meta, const std::vector<uint8_t>& data,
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
} // export
