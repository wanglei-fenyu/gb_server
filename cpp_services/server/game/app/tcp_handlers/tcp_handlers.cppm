// ============================================================================
// gb.server.game.app : tcp_handlers — GameTcpHandlers TCP 处理器
// ============================================================================
module;
#include <asio.hpp>
#include <asio/error.hpp>
#include <memory>
#include <functional>
#include <string>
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

export module gb.server.game.app : tcp_handlers;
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
// server/game/app/tcp_handlers/tcp_handlers.cppm — gate↔game 专线 TCP 适配层（薄）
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

    explicit GameTcpHandlers(Deps deps);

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

    /// 只淘汰属于该 epoch 的玩家数据缓存（旧 epoch 的离线通知不得清掉新会话的缓存）。
    void EvictPlayerData(uint64_t player_id, uint64_t epoch);

    Deps deps_;
    gb::metrics::GameMetrics metrics_;
    /// 每分片一份的玩家数据缓存/写队列；存储回调投回本 Worker 线程后执行。
    std::shared_ptr<PlayerDataSessions> data_;
};

} // namespace gb::game
} // export
