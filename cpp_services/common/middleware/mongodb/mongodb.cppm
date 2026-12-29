// ============================================================================
// gb.middleware.mongodb — 中间件头文件合并模块（S6）
// 源：middleware/mongodb/mongo_config.h, middleware/mongodb/mongo_config_loader.h, middleware/mongodb/mongo_manager.h
// ============================================================================
module;
#include <asio.hpp>
#include <bsoncxx/array/value.hpp>
#include <bsoncxx/document/value.hpp>
#include <cstdint>
#include <string>
#include <async_simple/coro/Lazy.h>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

export module gb.middleware.mongodb;
export import gb.base.misc;
export {
// ============================================================================
// common/middleware/mongodb/mongo_config.h — MongoDB 连接配置
//
// 只描述连接与连接池参数，不含驱动类型；URI 组装是纯逻辑，可单测。
// 配置里不出现业务库名 / 集合名：库名由业务调用时通过 mongo.Use / mongo.Db
// 或 MongoManager 的显式 db 参数传入，集合名是每次调用的参数，均由业务代码自行定义。
// config.yml 加载见 mongo_config_loader.h，Lua 表解析见 register_mongodb.cpp。
// ============================================================================

namespace gb
{

struct MongoConfig
{
    std::string host{"127.0.0.1"};
    uint16_t    port{27017};
    std::string user;
    std::string password;
    /// 认证库；为空时驱动默认使用 db 或 admin
    std::string auth_source;

    /// 连接池大小（mongocxx::pool 最大并发 client 数），1..64
    int pool_size{4};
    /// 执行阻塞 mongocxx 调用的 op 线程数，1..16
    int op_threads{2};
    /// 待执行任务队列上限（满则快速失败，不阻塞 Worker），1..65536
    int queue_capacity{256};

    int connect_timeout_ms{5000};
    int server_selection_timeout_ms{5000};
    int socket_timeout_ms{10000};

    /// 组装 mongodb:// URI（含认证转义、超时与 appName 参数；不含库名）。
    std::string BuildUri() const;
};

/// RFC 3986 百分号编码（用于 URI userinfo / 参数值）。
std::string MongoUriEncode(const std::string& s);

/// 校验 MongoDB database 名：非空、≤63 字节、不含 /\. "$*<>:|? 和 NUL。
bool ValidateDatabaseName(const std::string& db, std::string& err);

/// 校验 collection 名：非空、不含 NUL 与 '$'、不以 system. 开头。
bool ValidateCollectionName(const std::string& coll, std::string& err);

} // namespace gb

// ============================================================================
// common/middleware/mongodb/mongo_config_loader.h — config.yml mongodb: 段加载
//
// 与 redis_config_loader 对称：只读 ConfigLoader，不触碰网络；
// 口令支持 .env / ${VAR} / file:PATH（经 ResolveSecret）。
// ============================================================================


namespace gb
{

/// 从 config.yml 的 mongodb: 段加载并校验配置；失败返回 false 并填 err。
/// 配置缺失时不报错以外的副作用——是否需要启用以调用方是否调用为准。
bool LoadMongoConfig(MongoConfig& cfg, std::string& err);

} // namespace gb

// ============================================================================
// common/middleware/mongodb/mongo_manager.h — MongoDB 异步管理器
//
// 线程模型（与 etcd 中间件一致）：
//   - 连接池 mongocxx::pool 共享；阻塞的 mongocxx 调用全部投递到自有
//     Asio::thread_pool（op 线程，默认 2 条）执行，不占用 Worker 帧循环。
//   - **回调在 op 线程执行**：Lua 注册层通过 Worker::Post 投回发起 Worker；
//     C++ 业务（game 存档）也应在回调里自行投回目标 Worker。
//   - 队列有界（queue_capacity）：满了立即回 MongoError::QueueFull，不阻塞调用方。
//   - Init 同步建池并 ping 一次（受 server_selection_timeout_ms 约束）；
//     Shutdown 拒绝新任务、排空在途任务、销毁连接池。不可在回调内调用 Shutdown。
//   - 未 Init 时调用 Async* 会在调用线程立即回调 MongoError::NotInitialized。
//   - Sync* 为阻塞同步接口，直接在调用线程执行，仅供非 Worker 线程使用
//     （禁止在 Worker 帧循环 / Lua 协程 / op 线程回调中调用）。
//
// 与 Redis/PG 的差异：mongocxx 为同步 API，因此这里是「专用线程池 + 回投」
// 模式，而不是 IO 线程异步收发；Lua 侧仍保持同样的回调与 Await 写法。
// ============================================================================


namespace gb
{

namespace MongoError
{
constexpr int Ok             = 0;
constexpr int NotInitialized = -1;   // 未 Init / 已 Shutdown
constexpr int QueueFull      = -2;   // op 队列已满
constexpr int Closed         = -3;   // 正在关闭
constexpr int InvalidArg     = -4;   // 参数非法（空集合名等）
constexpr int DriverError    = -5;   // 驱动/网络/服务端错误（message 带详情）
} // namespace MongoError

struct MongoStatus
{
    int         code{MongoError::Ok};
    std::string message;

    bool ok() const noexcept { return code == MongoError::Ok; }
};

struct MongoUpdateResult
{
    int64_t matched{0};
    int64_t modified{0};
    bool    upserted{false};
};

/// InsertMany 结果：inserted=写入条数；ids=每个文档的 _id 文本（ObjectId→hex，
/// 字符串/整数/浮点→文本，其它类型为空串）
struct MongoInsertManyResult
{
    int64_t                  inserted{0};
    std::vector<std::string> ids;
};

/// 批量写结果（bulkWrite 聚合计数）
struct MongoBulkResult
{
    int64_t inserted{0};
    int64_t matched{0};
    int64_t modified{0};
    int64_t deleted{0};
    int64_t upserted{0};
};

/// 批量写单条操作类型
enum class MongoBulkOpKind
{
    InsertOne,
    UpdateOne,
    UpdateMany,
    ReplaceOne,
    DeleteOne,
    DeleteMany,
};

/// 批量写单条操作；按 kind 取用字段：
///   InsertOne      → doc
///   UpdateOne/Many → filter + (update 或 pipeline 二选一) + upsert
///   ReplaceOne     → filter + doc + upsert
///   DeleteOne/Many → filter
struct MongoBulkOp
{
    MongoBulkOpKind                         kind{MongoBulkOpKind::InsertOne};
    std::optional<bsoncxx::document::value> doc;
    std::optional<bsoncxx::document::value> filter;
    std::optional<bsoncxx::document::value> update;
    std::optional<bsoncxx::array::value>    pipeline;
    bool                                    upsert{false};
};

/// findOneAndUpdate / findOneAndReplace / findOneAndDelete 选项
struct MongoFindOneAndModifyOptions
{
    bool                                    return_after{false}; // false=改前，true=改后
    bool                                    upsert{false};
    std::optional<bsoncxx::document::value> sort;
    std::optional<bsoncxx::document::value> projection;
};

/// Aggregation 选项（Lua 表 { allow_disk_use = true, batch_size = 1000 }）
struct MongoAggregateOptions
{
    bool    allow_disk_use{false};
    int32_t batch_size{0}; // 0 = 驱动默认
};

/// 索引定义（Lua createIndex 的 keys + { name, unique, sparse }）
struct MongoIndexSpec
{
    bsoncxx::document::value keys;
    std::string              name; // 空 = 服务端按 keys 自动命名
    bool                     unique{false};
    bool                     sparse{false};

    MongoIndexSpec(bsoncxx::document::value k, std::string n = {}, bool u = false,
                   bool s = false)
        : keys(std::move(k)), name(std::move(n)), unique(u), sparse(s)
    {
    }
};

/// Find 选项（Lua 表 { limit=, skip=, sort={...}, projection={...} }）
struct MongoFindOptions
{
    int64_t limit{0};        // 0 = 不限制
    int64_t skip{0};
    std::optional<bsoncxx::document::value> sort;
    std::optional<bsoncxx::document::value> projection;
};

class MongoManager : public Singleton<MongoManager>
{
public:
    using InsertCb     = std::function<void(MongoStatus, bool)>;
    using DocCb        = std::function<void(MongoStatus, std::optional<bsoncxx::document::value>)>;
    using DocsCb       = std::function<void(MongoStatus, std::vector<bsoncxx::document::value>)>;
    using CountCb      = std::function<void(MongoStatus, int64_t)>;
    using UpdateCb     = std::function<void(MongoStatus, MongoUpdateResult)>;
    using InsertManyCb = std::function<void(MongoStatus, MongoInsertManyResult)>;
    using BulkWriteCb  = std::function<void(MongoStatus, MongoBulkResult)>;
    using StatusCb     = std::function<void(MongoStatus)>;

    MongoManager();
    ~MongoManager();

    MongoManager(const MongoManager&) = delete;
    MongoManager& operator=(const MongoManager&) = delete;

    /// 建立连接池并 ping 验证（同步）。已初始化时幂等返回 true。
    /// 失败时 err 带原因，内部保持未初始化状态。配置不含库名，库名由调用方传入。
    bool Init(const MongoConfig& cfg, std::string& err);

    /// 拒绝新任务 → 排空 op 任务 → 销毁连接池（幂等）。
    void Shutdown();

    bool IsInitialized() const noexcept;
    bool IsConnected() const noexcept;
    MongoConfig Config() const;

    // ── 异步原语 ──────────────────────────────────────────────────────────
    // 除参数错误/未初始化/队列满（立即在调用线程回调）外，回调在 op 线程执行。
    // 每个操作显式传入 db 与 coll（配置中不含库名/集合名，由业务临时定义）；
    // db / coll 在入队前校验，非法立即回调 MongoError::InvalidArg。

    void AsyncPing(std::function<void(MongoStatus)> cb);

    void AsyncInsertOne(const std::string& db, const std::string& coll,
                        bsoncxx::document::value doc, InsertCb cb);
    /// 一次插入多条；ordered=false 时遇错继续写入其余文档（错误/部分结果由驱动异常返回）
    void AsyncInsertMany(const std::string& db, const std::string& coll,
                         std::vector<bsoncxx::document::value> docs, bool ordered,
                         InsertManyCb cb);
    void AsyncFindOne(const std::string& db, const std::string& coll,
                      bsoncxx::document::value filter, MongoFindOptions opts, DocCb cb);
    void AsyncFind(const std::string& db, const std::string& coll,
                   bsoncxx::document::value filter, MongoFindOptions opts, DocsCb cb);
    /// 聚合管道：pipeline 为阶段数组，如 [ { $match: {...} }, { $group: {...} } ]
    void AsyncAggregate(const std::string& db, const std::string& coll,
                        bsoncxx::array::value pipeline, MongoAggregateOptions opts, DocsCb cb);
    void AsyncCount(const std::string& db, const std::string& coll,
                    bsoncxx::document::value filter, CountCb cb);

    /// update 为更新文档（如 { "$set": {...} }）；upsert=true 时无匹配则插入。
    void AsyncUpdateOne(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter, bsoncxx::document::value update,
                        bool upsert, UpdateCb cb);
    void AsyncUpdateMany(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter, bsoncxx::document::value update,
                         bool upsert, UpdateCb cb);
    /// pipeline 更新（MongoDB 4.2+）：pipeline 为阶段数组，如 [ { $set: { ... } } ]
    void AsyncUpdateOnePipeline(const std::string& db, const std::string& coll,
                                bsoncxx::document::value filter,
                                bsoncxx::array::value pipeline, bool upsert, UpdateCb cb);
    void AsyncUpdateManyPipeline(const std::string& db, const std::string& coll,
                                 bsoncxx::document::value filter,
                                 bsoncxx::array::value pipeline, bool upsert, UpdateCb cb);
    void AsyncReplaceOne(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter, bsoncxx::document::value replacement,
                         bool upsert, UpdateCb cb);
    /// 以 upsert=true 执行 UpdateOne 的语法糖
    void AsyncUpsert(const std::string& db, const std::string& coll,
                     bsoncxx::document::value filter, bsoncxx::document::value update,
                     UpdateCb cb);

    void AsyncDeleteOne(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter, CountCb cb);
    void AsyncDeleteMany(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter, CountCb cb);

    /// 批量写（混合 insert/update/replace/delete，一次往返）。
    /// ordered=true 遇首个错误即停止；false 继续执行其余操作（有错误时返回首个错误）。
    void AsyncBulkWrite(const std::string& db, const std::string& coll,
                        std::vector<MongoBulkOp> ops, bool ordered, BulkWriteCb cb);

    // ── 原子读改（findOneAndUpdate / findOneAndReplace / findOneAndDelete）──
    /// 原子查找并更新单文档；返回改前或改后文档（opts.return_after），无匹配返回 nullopt。
    void AsyncFindOneAndUpdate(const std::string& db, const std::string& coll,
                               bsoncxx::document::value filter,
                               bsoncxx::document::value update,
                               MongoFindOneAndModifyOptions opts, DocCb cb);
    /// 管道版原子查找并更新（MongoDB 4.2+）
    void AsyncFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                                       bsoncxx::document::value filter,
                                       bsoncxx::array::value pipeline,
                                       MongoFindOneAndModifyOptions opts, DocCb cb);
    void AsyncFindOneAndReplace(const std::string& db, const std::string& coll,
                                bsoncxx::document::value filter,
                                bsoncxx::document::value replacement,
                                MongoFindOneAndModifyOptions opts, DocCb cb);
    /// 原子查找并删除单文档；返回被删文档，无匹配返回 nullopt。
    void AsyncFindOneAndDelete(const std::string& db, const std::string& coll,
                               bsoncxx::document::value filter,
                               MongoFindOneAndModifyOptions opts, DocCb cb);

    /// 在指定 database 上执行任意原生命令（事务/管理/聚合命令逃生口）；结果文档原样返回。
    void AsyncRunCommand(const std::string& db, bsoncxx::document::value command, DocCb cb);

    // ── 索引与集合管理 ──────────────────────────────────────────────────────

    /// 创建索引（集合不存在时服务端会一并创建集合）；name 为空由服务端自动命名。
    void AsyncCreateIndex(const std::string& db, const std::string& coll,
                          MongoIndexSpec spec, StatusCb cb);
    /// 批量创建索引（一次往返）
    void AsyncCreateIndexes(const std::string& db, const std::string& coll,
                            std::vector<MongoIndexSpec> specs, StatusCb cb);
    void AsyncDropIndex(const std::string& db, const std::string& coll,
                        const std::string& name, StatusCb cb);
    void AsyncListIndexes(const std::string& db, const std::string& coll, DocsCb cb);
    void AsyncDropCollection(const std::string& db, const std::string& coll, StatusCb cb);

    // ── 同步接口（阻塞调用线程）────────────────────────────────────────────
    // 供离线工具、启动脚本、单测等非 Worker 线程使用：直接在调用线程取池连接
    // 执行阻塞的 mongocxx 调用（不经过 op 线程池，不受 queue_capacity 限制；
    // 并发上限受 pool_size 约束）。成功/失败均计入 ops/op_errors 指标。
    //
    // 禁止在 Worker 帧循环、Lua 协程或 op 线程回调里调用——会卡住调度甚至
    // 自阻塞；也不要在 Shutdown 期间调用（返回 Closed / NotInitialized）。
    // 阻塞时长受 socket_timeout_ms / server_selection_timeout_ms 约束。

    MongoStatus SyncPing();

    std::pair<MongoStatus, bool>
    SyncInsertOne(const std::string& db, const std::string& coll,
                  bsoncxx::document::value doc);
    std::pair<MongoStatus, MongoInsertManyResult>
    SyncInsertMany(const std::string& db, const std::string& coll,
                   std::vector<bsoncxx::document::value> docs, bool ordered = true);
    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter, MongoFindOptions opts = {});
    std::pair<MongoStatus, std::vector<bsoncxx::document::value>>
    SyncFind(const std::string& db, const std::string& coll,
             bsoncxx::document::value filter, MongoFindOptions opts = {});
    std::pair<MongoStatus, std::vector<bsoncxx::document::value>>
    SyncAggregate(const std::string& db, const std::string& coll,
                  bsoncxx::array::value pipeline, MongoAggregateOptions opts = {});
    std::pair<MongoStatus, int64_t>
    SyncCount(const std::string& db, const std::string& coll,
              bsoncxx::document::value filter);

    std::pair<MongoStatus, MongoUpdateResult>
    SyncUpdateOne(const std::string& db, const std::string& coll,
                  bsoncxx::document::value filter, bsoncxx::document::value update,
                  bool upsert = false);
    std::pair<MongoStatus, MongoUpdateResult>
    SyncUpdateMany(const std::string& db, const std::string& coll,
                   bsoncxx::document::value filter, bsoncxx::document::value update,
                   bool upsert = false);
    std::pair<MongoStatus, MongoUpdateResult>
    SyncUpdateOnePipeline(const std::string& db, const std::string& coll,
                          bsoncxx::document::value filter, bsoncxx::array::value pipeline,
                          bool upsert = false);
    std::pair<MongoStatus, MongoUpdateResult>
    SyncUpdateManyPipeline(const std::string& db, const std::string& coll,
                           bsoncxx::document::value filter, bsoncxx::array::value pipeline,
                           bool upsert = false);
    std::pair<MongoStatus, MongoUpdateResult>
    SyncReplaceOne(const std::string& db, const std::string& coll,
                   bsoncxx::document::value filter, bsoncxx::document::value replacement,
                   bool upsert = false);
    /// 以 upsert=true 执行 SyncUpdateOne 的语法糖
    std::pair<MongoStatus, MongoUpdateResult>
    SyncUpsert(const std::string& db, const std::string& coll,
               bsoncxx::document::value filter, bsoncxx::document::value update);

    std::pair<MongoStatus, int64_t>
    SyncDeleteOne(const std::string& db, const std::string& coll,
                  bsoncxx::document::value filter);
    std::pair<MongoStatus, int64_t>
    SyncDeleteMany(const std::string& db, const std::string& coll,
                   bsoncxx::document::value filter);

    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncRunCommand(const std::string& db, bsoncxx::document::value command);

    MongoStatus SyncCreateIndex(const std::string& db, const std::string& coll,
                                MongoIndexSpec spec);
    MongoStatus SyncCreateIndexes(const std::string& db, const std::string& coll,
                                  std::vector<MongoIndexSpec> specs);
    MongoStatus SyncDropIndex(const std::string& db, const std::string& coll,
                              const std::string& name);
    std::pair<MongoStatus, std::vector<bsoncxx::document::value>>
    SyncListIndexes(const std::string& db, const std::string& coll);
    MongoStatus SyncDropCollection(const std::string& db, const std::string& coll);

    std::pair<MongoStatus, MongoBulkResult>
    SyncBulkWrite(const std::string& db, const std::string& coll,
                  std::vector<MongoBulkOp> ops, bool ordered = true);

    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOneAndUpdate(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter,
                         bsoncxx::document::value update,
                         MongoFindOneAndModifyOptions opts = {});
    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                                 bsoncxx::document::value filter,
                                 bsoncxx::array::value pipeline,
                                 MongoFindOneAndModifyOptions opts = {});
    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOneAndReplace(const std::string& db, const std::string& coll,
                          bsoncxx::document::value filter,
                          bsoncxx::document::value replacement,
                          MongoFindOneAndModifyOptions opts = {});
    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOneAndDelete(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter,
                         MongoFindOneAndModifyOptions opts = {});

    // ── C++ 协程接口（与 Redis CoXxx 对称，co_await 后返回 {状态, 值}） ─────

    async_simple::coro::Lazy<MongoStatus>
    CoPing();
    async_simple::coro::Lazy<std::pair<MongoStatus, bool>>
    CoInsertOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value doc);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoInsertManyResult>>
    CoInsertMany(const std::string& db, const std::string& coll,
                 std::vector<bsoncxx::document::value> docs, bool ordered = true);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOne(const std::string& db, const std::string& coll,
              bsoncxx::document::value filter, MongoFindOptions opts);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
    CoFind(const std::string& db, const std::string& coll,
           bsoncxx::document::value filter, MongoFindOptions opts);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
    CoAggregate(const std::string& db, const std::string& coll,
                bsoncxx::array::value pipeline, MongoAggregateOptions opts = {});
    async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>>
    CoCount(const std::string& db, const std::string& coll,
            bsoncxx::document::value filter);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpdateOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter, bsoncxx::document::value update,
                bool upsert = false);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpdateMany(const std::string& db, const std::string& coll,
                 bsoncxx::document::value filter, bsoncxx::document::value update,
                 bool upsert = false);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpdateOnePipeline(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter, bsoncxx::array::value pipeline,
                        bool upsert = false);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpdateManyPipeline(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter, bsoncxx::array::value pipeline,
                         bool upsert = false);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoReplaceOne(const std::string& db, const std::string& coll,
                 bsoncxx::document::value filter, bsoncxx::document::value replacement,
                 bool upsert = false);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpsert(const std::string& db, const std::string& coll,
             bsoncxx::document::value filter, bsoncxx::document::value update);
    async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>>
    CoDeleteOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter);
    async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>>
    CoDeleteMany(const std::string& db, const std::string& coll,
                 bsoncxx::document::value filter);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoRunCommand(const std::string& db, bsoncxx::document::value command);
    async_simple::coro::Lazy<MongoStatus>
    CoCreateIndex(const std::string& db, const std::string& coll, MongoIndexSpec spec);
    async_simple::coro::Lazy<MongoStatus>
    CoCreateIndexes(const std::string& db, const std::string& coll,
                    std::vector<MongoIndexSpec> specs);
    async_simple::coro::Lazy<MongoStatus>
    CoDropIndex(const std::string& db, const std::string& coll, const std::string& name);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
    CoListIndexes(const std::string& db, const std::string& coll);
    async_simple::coro::Lazy<MongoStatus>
    CoDropCollection(const std::string& db, const std::string& coll);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoBulkResult>>
    CoBulkWrite(const std::string& db, const std::string& coll,
                std::vector<MongoBulkOp> ops, bool ordered = true);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOneAndUpdate(const std::string& db, const std::string& coll,
                       bsoncxx::document::value filter,
                       bsoncxx::document::value update,
                       MongoFindOneAndModifyOptions opts = {});
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOneAndUpdatePipeline(const std::string& db, const std::string& coll,
                               bsoncxx::document::value filter,
                               bsoncxx::array::value pipeline,
                               MongoFindOneAndModifyOptions opts = {});
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOneAndReplace(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter,
                        bsoncxx::document::value replacement,
                        MongoFindOneAndModifyOptions opts = {});
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOneAndDelete(const std::string& db, const std::string& coll,
                       bsoncxx::document::value filter,
                       MongoFindOneAndModifyOptions opts = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gb

/// 受控关闭（ServerApp 阶段 1 与 CloseRedisPool/ClosePgConnection 并列调用）。
void CloseMongo();
} // export
