#pragma once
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
#include "middleware/mongodb/mongo_config.h"
#include "misc/singleton.h"

#include <async_simple/coro/Lazy.h>
#include <bsoncxx/document/value.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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
    using InsertCb  = std::function<void(MongoStatus, bool)>;
    using DocCb     = std::function<void(MongoStatus, std::optional<bsoncxx::document::value>)>;
    using DocsCb    = std::function<void(MongoStatus, std::vector<bsoncxx::document::value>)>;
    using CountCb   = std::function<void(MongoStatus, int64_t)>;
    using UpdateCb  = std::function<void(MongoStatus, MongoUpdateResult)>;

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
    void AsyncFindOne(const std::string& db, const std::string& coll,
                      bsoncxx::document::value filter, MongoFindOptions opts, DocCb cb);
    void AsyncFind(const std::string& db, const std::string& coll,
                   bsoncxx::document::value filter, MongoFindOptions opts, DocsCb cb);
    void AsyncCount(const std::string& db, const std::string& coll,
                    bsoncxx::document::value filter, CountCb cb);

    /// update 为更新文档（如 { "$set": {...} }）；upsert=true 时无匹配则插入。
    void AsyncUpdateOne(const std::string& db, const std::string& coll,
                        bsoncxx::document::value filter, bsoncxx::document::value update,
                        bool upsert, UpdateCb cb);
    void AsyncUpdateMany(const std::string& db, const std::string& coll,
                         bsoncxx::document::value filter, bsoncxx::document::value update,
                         bool upsert, UpdateCb cb);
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

    /// 在指定 database 上执行任意命令（事务/管理类逃生口）；结果文档原样返回。
    void AsyncRunCommand(const std::string& db, bsoncxx::document::value command, DocCb cb);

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
    std::pair<MongoStatus, std::optional<bsoncxx::document::value>>
    SyncFindOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter, MongoFindOptions opts = {});
    std::pair<MongoStatus, std::vector<bsoncxx::document::value>>
    SyncFind(const std::string& db, const std::string& coll,
             bsoncxx::document::value filter, MongoFindOptions opts = {});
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

    // ── C++ 协程接口（与 Redis CoXxx 对称，co_await 后返回 {状态, 值}） ─────

    async_simple::coro::Lazy<MongoStatus>
    CoPing();
    async_simple::coro::Lazy<std::pair<MongoStatus, bool>>
    CoInsertOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value doc);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::optional<bsoncxx::document::value>>>
    CoFindOne(const std::string& db, const std::string& coll,
              bsoncxx::document::value filter, MongoFindOptions opts);
    async_simple::coro::Lazy<std::pair<MongoStatus, std::vector<bsoncxx::document::value>>>
    CoFind(const std::string& db, const std::string& coll,
           bsoncxx::document::value filter, MongoFindOptions opts);
    async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>>
    CoCount(const std::string& db, const std::string& coll,
            bsoncxx::document::value filter);
    async_simple::coro::Lazy<std::pair<MongoStatus, MongoUpdateResult>>
    CoUpdateOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter, bsoncxx::document::value update,
                bool upsert);
    async_simple::coro::Lazy<std::pair<MongoStatus, int64_t>>
    CoDeleteOne(const std::string& db, const std::string& coll,
                bsoncxx::document::value filter);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gb

/// 受控关闭（ServerApp 阶段 1 与 CloseRedisPool/ClosePgConnection 并列调用）。
void CloseMongo();
