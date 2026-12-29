// ============================================================================
// gb.server.db.core — 头文件合并模块（S8）
// 源：server/db_server/auth_logic.h, server/db_server/gateway_directory.h, server/db_server/auth_service.h, server/db_server/player_picker.h, server/db_server/group_ring.h, server/db_server/pg_catalog.h, server/db_server/pg_cluster.h, server/db_server/route_store.h, server/db_server/scene_store.h
// ============================================================================
module;
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <string>
#include <memory>
#include <functional>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
#include <set>

export module gb.server.db.core;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.middleware.etcd;
export import gb.middleware.postgres;
export import gb.middleware.redis;
export import gb.net.base;
export {
// ============================================================================
// server/db_server/auth_logic.h — 账号逻辑的纯函数部分（无 PG / Redis / HTTP）
//
// AuthService 与 HTTP / NATS 适配层共用这些规则，保证两条入口行为一致。
// ============================================================================

namespace gb::db
{

enum class AuthCode
{
    Ok                = 0,
    InvalidInput      = 1,
    UserExists        = 2,
    InvalidCredentials= 3,
    InternalError     = 4,
    GatewayNotFound   = 5,
};

struct RegisterResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
};

struct LoginResult
{
    AuthCode    code{AuthCode::InternalError};
    std::string message;
    uint64_t    player_id{0};
    std::string token;
    std::string gateway;
    int64_t     expires_in{0};
};

const char* CodeName(AuthCode code);

/// 用户名：3..32 位字母数字/下划线，首字符必须为字母。
bool ValidateUsername(const std::string& username, std::string& err);
/// 密码：8..128 字节，禁止空白字符。
bool ValidatePassword(const std::string& password, std::string& err);

// 玩家 ID 由 AuthService 在注册时通过 common 的雪花生成器分配
// （APP_DB + db 实例号，见 misc/snowflake.h）；登录按 username 查 players 拿回同一 ID。

} // namespace gb::db

// ============================================================================
// server/db_server/gateway_directory.h — db 侧在线 gateway 目录（etcd 快照视图）
//
// db HTTP /api/login 与 /api/session/verify 需要返回一个当前可连接的 gateway
// 地址。地址不再在进程启动时从 config.yml 算死，而是每次请求实时读 etcd
// 服务发现快照（/<cluster>/services/<name>/<instance>，由 ServiceDirectory 维护）：
//   - 组归属由 DynamicGroupRing 从在线 game 的 -w 权重实时聚合决定（与 route.pick 一致）；
//   - 只返回同组且当前在线的 gateway，gateway 扩缩容 / 上下线立即生效；
//   - Redis 里缓存的旧地址若已不在线，会被重新挑选覆盖。
// ============================================================================

namespace gb
{
class PlayerPicker;
} // namespace gb

namespace gb::db
{

class DynamicGroupRing;

/// 抽象：实时查询在线 gateway（实现可替换，便于单测与后续换数据源）。
class IGatewayDirectory
{
public:
    virtual ~IGatewayDirectory() = default;

    /// 为玩家挑一个同组在线 gateway（ip:port）；同组无可用实例返回空串。
    virtual std::string PickForPlayer(uint64_t player_id) const = 0;

    /// 某地址当前是否仍在线（用于判断 Redis 中缓存的旧地址是否过期）。
    virtual bool IsOnline(const std::string& addr) const = 0;
};

/// etcd 实现：读 ServiceDirectory 的 gateway 快照，按 DynamicGroupRing 实时选组。
class EtcdGatewayDirectory : public IGatewayDirectory
{
public:
    EtcdGatewayDirectory(std::shared_ptr<gb::ServiceDirectory> directory,
                         std::shared_ptr<DynamicGroupRing>    ring);

    std::string PickForPlayer(uint64_t player_id) const override;
    bool        IsOnline(const std::string& addr) const override;

private:
    std::shared_ptr<gb::ServiceDirectory> directory_;
    std::shared_ptr<DynamicGroupRing>     ring_;
};

} // namespace gb::db

// ============================================================================
// server/db_server/auth_service.h — 账号/会话/玩家数据的业务逻辑（无 HTTP 依赖）
//
// HTTP 与 NATS 两套入口共用本类：所有结果通过回调返回结构化值，
// 不出现 HttpServer::Response，便于独立替换入口与编写单测。
// ============================================================================


namespace gb::db
{

struct PlayerData
{
    uint64_t    player_id{0};
    std::string username;
    int         level{1};
    int64_t     exp{0};
};

class AuthService
{
public:
    using RegisterCb = std::function<void(const RegisterResult&)>;
    using LoginCb    = std::function<void(const LoginResult&)>;
    using LoadCb     = std::function<void(int code, const PlayerData&)>;

    AuthService(std::shared_ptr<gb::PgConnectionGroup> db,
                RedisConnectionPool* redis,
                std::shared_ptr<IGatewayDirectory> gateways,
                int64_t session_ttl_sec,
                int db_instance_id,
                gb::metrics::AuthMetrics metrics = {});

    /// 注册：校验 → 查重 → 雪花分配玩家 ID → Argon2id → 写 users + players → 记录在线网关提示。
    void Register(const std::string& username, const std::string& password, RegisterCb cb);
    /// 登录：校验密码（含旧哈希渐进升级）→ 按 username 查 players 取 player_id → 签发会话。
    void Login(const std::string& username, const std::string& password, LoginCb cb);
    /// 加载玩家数据（players 表；无记录时返回初始数据，本次只跑通流程）。
    void LoadPlayer(uint64_t player_id, const std::string& username, LoadCb cb);

    // 建表 DDL 已迁到 resource/sql/user/V001__init.sql，由 PgCluster 在启动时按版本执行。
    // 以后改表结构只改 SQL 文件，本类不再持有任何 DDL。

private:
    void IssueSession(std::string username, uint64_t player_id, LoginCb cb);
    /// 写 players 初始记录；ON CONFLICT 未插入（极低概率的雪花 ID 撞车）时换号重试。
    void CreatePlayerRecord(const std::string& username, uint64_t player_id, int attempts,
                            std::function<void(uint64_t player_id, bool ok)> done);

    std::shared_ptr<gb::PgConnectionGroup> db_;
    RedisConnectionPool*              redis_{nullptr};
    /// 在线 gateway 目录（etcd 服务发现快照）：探测 Redis 里的地址是否仍在线并实时重选。
    std::shared_ptr<IGatewayDirectory> gateways_;
    int64_t                           session_ttl_sec_{86400};
    gb::metrics::AuthMetrics          metrics_;
    /// 玩家 ID 生成器：服务类型 APP_DB + 本进程实例号（进程内线程安全，见 misc/snowflake.h）。
    gb::Snowflake                     player_ids_;
};

} // namespace gb::db

// ============================================================================
// server/db_server/player_picker.h — 首次登录的 game 选址（纯逻辑，无 IO）
//
// 两级决策：
//   1) 玩家 ID 一致性 hash 落到组（每组的权重由在线 game 的 -w 权重汇总而来）
//   2) 组内按 load / (capacity * weight) 比例挑最闲的健康 game 实例
// 组权重来源：db 从 etcd 在线 game 快照实时聚合，不再读静态 groups 配置。
// 本类内部加锁，可被多个逻辑 Worker / HTTP 线程并发读取。
// ============================================================================

namespace gb
{

struct GameNode
{
    int         group{0};
    int         instance{0};
    int         load{0};
    int         capacity{0};
    bool        healthy{true};
    std::string subject;
    /// 机器性能权重（启动参数 -w，默认 1）；越大分到的组权重与组内流量越多。
    int         weight{1};
};

class PlayerPicker
{
public:
    /// 依据「组号 → 权重」与 virtual_nodes 构建 hash 环。
    /// 组权重越大环上虚拟节点越多；权重之和过大时等比压缩，避免环无限膨胀。
    bool Init(const std::map<int, int>& group_weights, int virtual_nodes,
              std::string& err);
    /// 清空环（无在线 game 时调用，之后 PickGroup 返回 -1）。
    void Clear();

    /// 玩家 ID → 组号；环为空返回 -1。
    int PickGroup(uint64_t player_id) const;

    /// 完整选址：先定组再挑组内最闲实例；无可用实例返回 false 并写 err。
    bool PickGame(uint64_t player_id, const std::vector<GameNode>& nodes,
                  GameNode& out, std::string& err) const;

    /// 当前环（copy，供单测/诊断）；元素为 (hash, group)。
    std::vector<std::pair<uint64_t, int>> Ring() const;
    std::size_t                           RingSize() const;

    /// FNV-1a 64 位（跨平台确定性，供单测与 Go 侧复现）。
    static uint64_t Hash(const std::string& s);

private:
    int PickGroupLocked(uint64_t player_id) const;

    mutable std::mutex                    mutex_;
    std::vector<std::pair<uint64_t, int>> ring_; ///< 已排序的 (hash, group)
};

} // namespace gb

// ============================================================================
// server/db_server/group_ring.h — 从 etcd 在线 game 动态维护选组权重环
//
// 玩家首次登录选组不再读 config.yml 的 groups 段：
//   - 每台 game 启动时用 -w 声明性能权重（默认 1），注册进 etcd JSON 的 weight；
//   - 组权重 = 该组当前在线 game 的 weight 之和（某组全部下线即自动从环中消失）；
//   - 在线 game 快照变化（上下线 / 改权重重启）时重建 PlayerPicker 的 hash 环，
//     新玩家按实时权重分布，已有玩家由 Redis 花名册固定不迁移。
//
// 调用方（route.pick Worker、HTTP 登录线程）每次选址前调用 Sync() 即可；
// 内部加锁并在权重表未变时直接返回，不会每次请求都重建环。
// ============================================================================


namespace gb::db
{

/// 从在线 game 实例快照聚合每组权重：组内 weight 之和（缺失/0 按 1）。
std::map<int, int> GroupWeightsFromGames(const std::vector<gb::ServiceInstance>& games);

class DynamicGroupRing
{
public:
    DynamicGroupRing(std::shared_ptr<gb::PlayerPicker>      picker,
                     std::shared_ptr<gb::ServiceDirectory> games,
                     int                                     virtual_nodes);

    /// 若目录中在线 game 的组权重表变化则重建选组环；成功返回 true。
    bool Sync(std::string* err = nullptr);

    std::shared_ptr<gb::PlayerPicker> Picker() const { return picker_; }
    /// 当前环使用的组权重（copy）；无在线 game 时为空。
    std::map<int, int> Weights() const;

private:
    std::shared_ptr<gb::PlayerPicker>      picker_;
    std::shared_ptr<gb::ServiceDirectory>  games_;
    int                                    virtual_nodes_{64};
    mutable std::mutex                     mutex_;
    std::map<int, int>                     weights_;
    bool                                   initialized_{false};
};

} // namespace gb::db

// ============================================================================
// server/db_server/pg_catalog.h — SQL 文件目录契约（纯逻辑，不碰 PG / 网络）
//
// 唯一事实源是 resource/sql/ 目录：
//   resource/sql/<database>/V<序号>__<描述>.sql
//     - 目录名 = PostgreSQL 的 database 名（user / game / order ...）
//     - 文件名 = migration 版本，按序号升序执行，从 1 开始连续
// 加一个库 = 加一个目录；改表结构 = 加一个 V002__*.sql；配置零改动。
//
// 本类只负责扫描与校验，产出给 PgCluster 消费；不读文件内容、不连数据库。
// 业务专属契约放 server/db_server/，不进 common/（common 只放公共通用与中间件接入）。
// ============================================================================

namespace gb::db
{

struct SqlMigration
{
    uint32_t    version{0};
    std::string path;        ///< 文件完整路径（供 PgCluster 读取内容）
    std::string filename;
    std::string description;
};

struct SqlDatabase
{
    std::string              name;
    std::string              dir;
    std::vector<SqlMigration> migrations; ///< 按 version 升序
};

class PgCatalog
{
public:
    /// 扫描 root 下的所有库目录；失败返回 false 且 err 带具体路径与原因。
    static bool Load(const std::string& root, std::vector<SqlDatabase>& out, std::string& err);

    /// 解析 "V001__init.sql" 这类文件名（单测可直接注入）。
    static bool ParseMigrationFile(const std::string& filename, SqlMigration& out,
                                   std::string& err);

    /// PG 标识符白名单：^[a-z_][a-z0-9_]*$，长度 <= 63。
    /// 库名 / schema 名都要过它，避免把配置内容拼进 DDL 造成注入。
    static bool IsValidIdentifier(const std::string& name);

    /// 版本记录表名（建在目标 schema 里，由 PgCluster 维护）。
    static constexpr const char* kMigrationTable = "schema_migrations";
};

} // namespace gb::db

// ============================================================================
// server/db_server/pg_cluster.h — 一个 PG 实例上的多 database 集群
//
// 职责（业务专属，放 server/db_server/ 而非 common/）：
//   1. 用维护库连接查 pg_database，缺哪个 CREATE DATABASE 哪个（存在就跳过）
//   2. 每个 database 一个 PgConnectionGroup（pool_size 条连接），共享
//      host/port/user/password，只换 dbname；连接串带
//      options=-csearch_path=<schema>，dev/test/prod 环境隔离
//   3. 每个库按 <schema>.schema_migrations 记录，顺序执行未跑过的 V<序号>__*.sql
//
// 全部走异步回调 API，不阻塞启动线程；连接组对象在构造时就创建，
// Get() 可立即返回给 AuthService 等业务模块持有，等 Start() 连上后即可用。
// 启动期 DDL / migration 只在连接组的 Primary() 上串行执行，其余连接
// 在该库就绪后并行补齐，因此不会重复跑版本脚本。
// ============================================================================


namespace gb::db
{

class PgCluster final : public std::enable_shared_from_this<PgCluster>
{
public:
    using ReadyCb = std::function<void(bool ok, const std::string& err)>;

    /// @param base                共享连接参数（database 字段会被逐个覆盖）
    /// @param schema              环境 schema（dev/test/prod），已过标识符白名单
    /// @param maintenance_database 建库时连的库（通常是 postgres），不带 search_path
    PgCluster(Asio::io_context& io_ctx, gb::DbConfig base, std::string schema,
              std::vector<SqlDatabase> databases, std::string maintenance_database);

    /// 异步启动：建库 → 连库 → 跑 migration，完成时回调（可能跨多个 IO 回调）。
    void Start(ReadyCb cb);
    /// 关闭全部连接（幂等）。
    void AsyncClose();

    /// 取某个 database 的连接组；未声明的库返回 nullptr。
    std::shared_ptr<gb::PgConnectionGroup> Get(const std::string& database) const;
    const std::string& schema() const { return schema_; }
    const std::vector<SqlDatabase>& databases() const { return databases_; }

private:
    gb::DbConfig ConfigFor(const std::string& database, bool with_schema) const;

    void EnsureDatabase(size_t index, const ReadyCb& cb);
    void ConnectDatabase(size_t index, const ReadyCb& cb);
    void InitSchema(size_t index, const ReadyCb& cb);
    void InitMigrationTable(size_t index, const ReadyCb& cb);
    void LoadApplied(size_t index, const ReadyCb& cb);
    void ApplyNext(size_t index, size_t mig_index, const ReadyCb& cb);
    void FinishDatabase(size_t index, bool ok, const std::string& err, const ReadyCb& cb);
    void Fail(const ReadyCb& cb, const std::string& err);

    Asio::io_context&                                  io_ctx_;
    gb::DbConfig                                       base_;
    std::string                                        schema_;
    std::vector<SqlDatabase>                           databases_;
    std::string                                        maintenance_database_;
    std::shared_ptr<gb::PgConnection>                  maintenance_conn_;
    std::map<std::string, std::shared_ptr<gb::PgConnectionGroup>> groups_;
    /// 当前库已执行的版本（串行迁移，无需加锁）。
    std::set<uint32_t>                                 applied_;
    size_t                                             failed_{0};
    std::string                                        errors_;
    bool                                               closed_{false};
};

} // namespace gb::db

// ============================================================================
// server/db_server/route_store.h — 玩家路由花名册（Redis 权威 + 内存视图）
//
// Redis：<cluster>:player_route:<player_id> → PlayerRoute JSON（SETEX；主清理是玩家下线时
//        gateway 发的 MT_Route_Del（带 epoch 条件删除），TTL 只作删除丢失时的兜底）
// 纯逻辑：RouteTable 维护内存视图与 epoch 递增；可独立单测，不碰网络。
// ============================================================================


// glaze 反射要求外部链接
struct GbPlayerRoute
{
    uint64_t    player_id{0};
    std::string username;
    int         group{0};
    int         game_instance{0};
    std::string gate_addr;
    uint64_t    epoch{0};
    std::string subject;
};

namespace gb::db
{

using PlayerRoute = ::GbPlayerRoute;

bool EncodeRoute(const PlayerRoute& route, std::string& out);
bool DecodeRoute(const std::string& json, PlayerRoute& out);

struct RouteOptions
{
    /// 路由键前缀，由 db 按集群生成：`<cluster>:player_route:`
    std::string key_prefix;
    /// 兜底 TTL（秒）：默认 7 天，远大于会话时长；正常下线会立即删除路由。
    int         ttl_sec{604800};
};

/// 内存视图：只做增删查与 epoch 递增，供选址与单测使用。
/// 每片独占一份 RouteTable；加内部互斥是因为 Redis 异步回调可能落在 IO 线程，
/// 与分片 Worker 线程对同一片表的读写并发。
class RouteTable
{
public:
    bool        Set(const PlayerRoute& route, std::string& err);
    /// 删除：epoch==0 无条件删（兼容旧调用）；epoch!=0 仅当现存路由 epoch 一致才删，
    /// 旧会话延迟到达的下线通知不会误删玩家重新登录后写入的新路由。
    bool        Del(uint64_t player_id, uint64_t epoch = 0);
    /// 返回内部指针（有效期至下一次增删改）；单测/诊断使用。
    const PlayerRoute* Get(uint64_t player_id) const;
    /// 签发新 epoch：毫秒时间戳起步、进程内严格递增（删除路由 / 进程重启都不回落），
    /// 避免重新登录拿到与旧会话相同的 epoch 使下线条件删除失效。
    uint64_t    NextEpoch(uint64_t player_id) const;
    std::size_t Size() const;
    void        Clear();

private:
    mutable std::mutex              mutex_;
    std::map<uint64_t, PlayerRoute> routes_;
};

/// Redis 读写（回调式；失败通过 code 返回，不抛异常、不打日志到业务层）。
class RouteStore
{
public:
    using GetCb = std::function<void(int code, const PlayerRoute&)>;
    using SetCb = std::function<void(int code)>;

    RouteStore(RedisConnectionPool* pool, RouteOptions opts)
        : pool_(pool), opts_(std::move(opts)) {}

    std::string Key(uint64_t player_id) const;

    void AsyncGet(uint64_t player_id, GetCb cb);
    void AsyncSet(const PlayerRoute& route, SetCb cb);
    /// epoch==0 无条件删；epoch!=0 用 Lua 原子比较 JSON 里的 epoch 一致才删（CAS）。
    void AsyncDel(uint64_t player_id, uint64_t epoch, SetCb cb);

    const RouteOptions& Options() const { return opts_; }

private:
    RedisConnectionPool* pool_{nullptr};
    RouteOptions         opts_;
};

} // namespace gb::db

// ============================================================================
// server/db_server/scene_store.h — 片归属表 + 玩家场景位置（Redis，db 代理）
//
// 两个键，读写都只走本模块（game / scene 通过 db.req 请求，不直连 Redis）：
//   - hash  <cluster>:slices               field=slice_id → SliceRoute JSON（权威归属）
//           首次进入时一处 Lua 内 HGET + HSET 完成「已有返回 / 没有登记」，
//           直接返回权威值；不发 pub/sub、不维护本地快照。
//   - key   <cluster>:player_scene:<player_id> → PlayerScene JSON（覆盖写，进/切场景成功后写）
//           删除按 scene_instance + slice_id 条件删（旧场景延迟 leave 不会误删新位置）；
//           长 TTL 仅作删除丢失时的兜底。
// ============================================================================


// glaze 反射要求全局命名空间 + 外部链接
struct GbPlayerScene
{
    uint64_t    player_id{0};
    uint64_t    slice_id{0};
    int         scene_instance{0};
    std::string kcp_addr;
};

namespace gb::db
{

using PlayerScene = ::GbPlayerScene;

bool EncodePlayerScene(const PlayerScene& scene, std::string& out);
bool DecodePlayerScene(const std::string& json, PlayerScene& out);

struct SceneStoreOptions
{
    /// 片归属 hash 键：`<cluster>:slices`
    std::string slice_hash_key;
    /// 玩家场景位置键前缀：`<cluster>:player_scene:`
    std::string presence_prefix;
    /// 兜底 TTL（秒）：默认 7 天；玩家离开场景/离线会立即条件删除。
    int         ttl_sec{604800};
};

class SceneStore
{
public:
    using ResolveCb = std::function<void(int code, const SliceRoute&)>;
    using GetCb     = std::function<void(int code, const PlayerScene&)>;
    using SetCb     = std::function<void(int code)>;

    SceneStore(RedisConnectionPool* pool, SceneStoreOptions opts)
        : pool_(pool), opts_(std::move(opts)) {}

    std::string SceneKey(uint64_t player_id) const;

    /// 片归属解析：已登记返回现有记录；未登记则用 candidate 首次登记。
    /// 一条 Lua 原子完成 HGET + HSET，返回 Redis 里的权威 JSON。
    void AsyncResolveSlice(uint64_t slice_id, const SceneCandidate& candidate,
                           uint64_t epoch, ResolveCb cb);

    void AsyncGetScene(uint64_t player_id, GetCb cb);
    /// 覆盖写玩家当前位置（上线/进场景/切图成功后调用，SETEX 刷新兜底 TTL）。
    void AsyncBindScene(const PlayerScene& scene, SetCb cb);
    /// 条件删除：仅当现存记录的 scene_instance + slice_id 与调用方一致才删；
    /// 键不存在或已被新场景覆盖都视为幂等成功。
    void AsyncUnbindScene(uint64_t player_id, int scene_instance, uint64_t slice_id,
                          SetCb cb);

    const SceneStoreOptions& Options() const { return opts_; }

private:
    RedisConnectionPool* pool_{nullptr};
    SceneStoreOptions    opts_;
};

} // namespace gb::db
} // export
