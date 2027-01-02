// ============================================================================
// gb.server.game.core : data — PlayerData 与 IPlayerDataStore/MongoPlayerDataStore
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <functional>
#include <memory>
#include <vector>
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
// server/game/core/data/data.cppm — 玩家业务数据（MongoDB player_data）
//
// 数据落在 MongoDB 库 `<cluster>_game` 的 player_data 集合（集群隔离；配置里不写库名/集合名，
// 由业务代码定义）；文档以 player_id（十进制字符串，避免雪花 ID 超 int64
// 丢精度）为唯一索引，字段：player_id / level / exp / created_at / updated_at。
// 集合与索引在 game 启动时 EnsurePlayerDataSchema 创建（不存在则创建）。
//
// 序列化：PlayerData 由 glaze 直接与 BSON 互转（glz::write_bson / glz::read_bson），
// 字段名即文档字段名；新增存档字段只需在 struct 里加成员（可增量更新的类型见 data.cpp）。
// 写回：内存态保存 last-persisted 基线，落库时只对差异字段做 $set；无差异不访问 Mongo。
// ============================================================================

namespace gb::game
{

inline constexpr const char* kPlayerDataCollection = "player_data";

/// 玩家数据所在 MongoDB 库名：`<cluster>_game`（由 GB_CLUSTER 派生）。
std::string PlayerDataDb();

/// 玩家业务数据（仅可持久化字段；字段名 = Mongo 文档字段名，不要放运行时/临时状态）。
/// 当前支持增量更新的字段类型：整型/浮点/布尔/字符串/枚举，以及可递归展开的嵌套结构体。
/// 容器字段（vector/map 等）暂不支持增量 diff（会在编译期报错），新增时请扩展 DiffFields。
struct PlayerData
{
    int     level{1};
    int64_t exp{0};
};

struct PlayerDataResult
{
    int         code{0};
    std::string message;
    bool        exists{false};
    int         level{0};
    int64_t     exp{0};
    bool        created{false}; // SavePatch 时：true=本次 upsert 新建了文档
    bool        changed{false}; // SavePatch 时：false=与基线一致，本次未访问 Mongo
};

/// 玩家数据存储抽象（GameTcpHandlers 只依赖它，单测可注入 fake）。
class IPlayerDataStore
{
public:
    using Done = std::function<void(const PlayerDataResult&)>;
    virtual ~IPlayerDataStore() = default;

    /// 按 player_id 查文档；不存在返回 code=0、exists=false（调用方以默认 PlayerData 建内存态）。
    /// 读失败（Mongo 不可用/数据非法）返回 code!=0，调用方不得用默认值覆盖存档。
    virtual void Load(uint64_t player_id, Done done) = 0;

    /// 增量保存：只把 current 相对 baseline 的变化字段做 `$set`（另附 updated_at）；
    /// 无变化且 force=false 时直接成功返回 changed=false，不访问 Mongo。
    /// force=true 用于文档尚不存在的首次写入（即使值等于默认也落库，保证文档存在）。
    /// 成功后调用方 Commit 基线。
    virtual void SavePatch(uint64_t player_id, const PlayerData& current,
                           const PlayerData& baseline, bool force, Done done) = 0;
};

/// PlayerData Get/Set 结果码（handler 原样回给客户端；0 成功）。
enum PlayerDataCode : int
{
    kPlayerDataOk               = 0,
    kPlayerDataStoreUnavailable = 4,
    kPlayerDataStale            = 5, ///< 请求所属 epoch/generation 已被新会话或淘汰取代
    kPlayerDataStoreError       = 6, ///< 存储读写失败
};

/// 校验玩家数据字段（level 1..10000，exp >= 0）。
bool ValidatePlayerData(int level, int64_t exp, std::string& err);

/// 启动阶段调用（非 Worker 线程）：确保集合与 player_id 唯一索引存在。
/// 需 MongoManager 已初始化；失败返回 false 并填 err。
bool EnsurePlayerDataSchema(std::string& err);

/// 玩家数据的内存态：current（业务可改）与 baseline（上次成功落库的快照）。
/// 仅由所属玩家所在 Worker 线程访问（game 的 PlayerData 消息按 player_id 路由到固定分片）。
class PlayerDataState
{
public:
    PlayerDataState() = default;

    /// 文档不存在：以默认值开始，并把基线设为默认值（首次写入会插入完整文档）。
    void CreateDefault();
    /// 从 Mongo 读到的存档恢复内存态并同步基线。
    void LoadPersisted(const PlayerData& persisted);

    /// 业务修改入口（修改后 Dirty()/落库 diff 自动检测，不依赖手工置脏标记）。
    PlayerData&       Mutable() { return current_; }
    const PlayerData& Current() const { return current_; }
    const PlayerData& Baseline() const { return baseline_; }

    /// current 与 baseline 是否有任一字段不同。
    bool Dirty() const;
    /// 落库成功后把基线推进到当前值。
    void Commit() { baseline_ = current_; }
    /// 落库成功后只把基线推进到本次成功落库的快照；不覆盖 current（期间可能有更新的 Set 在排队）。
    void CommitSaved(const PlayerData& saved) { baseline_ = saved; }
    /// 落库失败：丢弃未落库的 current 修改，回到最后一次成功落库的基线。
    void Rollback() { current_ = baseline_; }

private:
    PlayerData current_{};
    PlayerData baseline_{};
};

/// 玩家数据内存条目：只有同一 epoch + generation 的存储回调才能改它。
/// generation 标识一次缓存生命周期（换 epoch、淘汰后重建都会分配新值）；
/// write_version 是每次接受 Set 后递增的写版本，用于判断保存覆盖了哪些请求。
struct PlayerDataEntry
{
    PlayerDataState state;
    uint64_t        epoch{0};
    uint64_t        generation{0};
    uint64_t        write_version{0};
    bool            exists{false}; // 存档文档是否存在（决定首次写入是否强制插入）
};

/// 每个分片一份的玩家数据会话状态机（纯逻辑，不直接依赖 NATS/Worker/Mongo 实现）。
///
/// 线程模型：Get/Set/Evict/Clear/Peek 必须在同一线程（拥有该玩家的 Worker）调用；
/// 存储回调先经 PostProvider 取得的 Post 投回该线程，再修改状态/触发回调。
/// 回调里不得重入本对象（handler 只做回包/记指标）。
///
/// 规则：
///   - 缓存条目带 epoch 与 generation；旧 epoch 的 Get/Set 直接返回 Stale，不影响新条目。
///   - 加载中的占位条目可被更新的 epoch 取代；旧加载完成因 generation 不匹配被丢弃，
///     旧等待者已按 Stale 回错，不会拿到新 epoch 的条目。
///   - 每玩家同一时刻最多一个 SavePatch 在途；期间到达的 Set 只更新期望值并排队，
///     在途保存结束后用最新期望值合并保存。写失败时本批请求返回存储错误、内存态回退到
///     基线，并继续尝试排队中的更新请求；在途旧代次写只保留阻塞闸门，结果绝不落到新条目。
///   - 加载失败不保留占位条目（下一次请求重新加载）；淘汰无法取消已发出的存储 IO。
class PlayerDataSessions
{
public:
    using Post         = std::function<void(std::function<void()>)>;
    using PostProvider = std::function<Post()>;
    using GetDone      = std::function<void(PlayerDataEntry* entry, int code, const std::string& message)>;
    /// level/exp 是本次请求自己提交的值；created/changed 来自覆盖该请求的保存结果。
    using SetDone      = std::function<void(int code, const std::string& message, int level, int64_t exp,
                                            bool created, bool changed)>;

    /// store 可为 nullptr：此时请求返回 kPlayerDataStoreUnavailable。
    /// PostProvider 在发起存储请求的线程上调用，返回的 Post 必须能把任务投回同一线程；
    /// 返回空 Post 时同步执行（仅用于单测/无 Worker 场景）。
    PlayerDataSessions(std::shared_ptr<IPlayerDataStore> store, PostProvider post);
    ~PlayerDataSessions();
    PlayerDataSessions(const PlayerDataSessions&) = delete;
    PlayerDataSessions& operator=(const PlayerDataSessions&) = delete;

    /// 取/加载 pid 在 epoch 下的内存态；命中缓存同步回调，否则加载完成后回调。
    /// 每个回调恰好调用一次；epoch 已被更新会话取代时返回 kPlayerDataStale 且 entry=nullptr。
    void Get(uint64_t player_id, uint64_t epoch, GetDone done);
    /// 写入并持久化；同一玩家按调用顺序串行落库（合并最新期望值）。每个回调恰好调用一次。
    void Set(uint64_t player_id, uint64_t epoch, int level, int64_t exp, SetDone done);
    /// 淘汰缓存：epoch==0 无条件；否则仅当当前条目属于该 epoch。旧 epoch 的淘汰不影响新条目。
    /// 在途保存在回调前保留闸门，只阻止其结果应用到缓存。
    bool Evict(uint64_t player_id, uint64_t epoch);
    /// 清空全部缓存与等待者（测试/收尾）；在途回调返回后因找不到条目被忽略。
    void Clear();
    /// 当前有缓存条目的玩家数（含加载中的占位条目）。
    std::size_t Size() const;
    /// 当前条目指针（加载中为占位条目）；不存在返回 nullptr。仅用于诊断/单测。
    const PlayerDataEntry* Peek(uint64_t player_id) const;
    /// 该玩家当前是否有一个 SavePatch 在途。
    bool SaveInFlight(uint64_t player_id) const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

/// 当前值相对基线的**顶层**变化字段名（按字段声明顺序）；无变化返回空。
/// 用于指标/日志与单测断言，不参与实际写入。
std::vector<std::string> ChangedPlayerDataFields(const PlayerData& current, const PlayerData& baseline);

/// 诊断/单测辅助：把 current 相对 baseline 的变更构造为 `$set` 子文档的 BSON 字节
/// （嵌套结构展平为点号路径；无变化时 bson 为空）。生产路径由 MongoPlayerDataStore 直接构造。
bool BuildPlayerDataSetPatch(const PlayerData& current, const PlayerData& baseline,
                             std::string& bson, bool& changed, std::string& err);

/// 诊断/单测辅助：glaze BSON 编解码（字段名即文档字段名；读取时忽略未知字段以兼容旧/新版本）。
bool EncodePlayerDataBson(const PlayerData& data, std::string& bson, std::string& err);
bool DecodePlayerDataBson(const std::string& bson, PlayerData& data, std::string& err);

/// MongoDB 实现（MongoManager AsyncFindOne / AsyncUpsert；回调在 op 线程执行，
/// 调用方负责投回发起 Worker）。
class MongoPlayerDataStore final : public IPlayerDataStore
{
public:
    void Load(uint64_t player_id, Done done) override;
    void SavePatch(uint64_t player_id, const PlayerData& current,
                   const PlayerData& baseline, bool force, Done done) override;
};

} // namespace gb::game
} // export
