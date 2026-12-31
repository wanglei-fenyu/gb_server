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
#include <unordered_map>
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

    /// 玩家业务数据的内存态（按 player_id 固定在该玩家所属 Worker 上访问，无锁）。
    /// epoch 记录加载时的会话代次：顶号/换 game 后 epoch 变化会自动重新从存档加载。
    struct PlayerDataEntry
    {
        PlayerDataState state;
        uint64_t        epoch{0};
        bool            exists{false}; // 存档文档是否存在（决定首次写入是否强制插入）
    };
    using PlayerDataReady = std::function<void(PlayerDataEntry* entry, int code, const std::string& message)>;
    /// 取/加载玩家数据内存态（必须在所属 Worker 线程调用；回调也在该线程同步触发）。
    void WithPlayerDataEntry(uint64_t player_id, uint64_t epoch, PlayerDataReady ready);
    void EvictPlayerData(uint64_t player_id);

    Deps deps_;
    gb::metrics::GameMetrics metrics_;
    std::unordered_map<uint64_t, PlayerDataEntry> data_entries_;
};

} // namespace gb::game
} // export
