// ============================================================================
// gb.server.game.core : data — PlayerData 与 IPlayerDataStore/MongoPlayerDataStore
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <functional>
class PlayerLoginReq;
class PlayerLoginResp;
class PlayerLoadResp;
class ClientMessage;
class EchoMessage;
class RouteRequest;

export module gb.server.game.core : data;
import gb.middleware.etcd;
import :login;
export {
// ============================================================================
// server/game/core/data/game_core-data.cppm — 玩家业务数据（MongoDB player_data）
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
