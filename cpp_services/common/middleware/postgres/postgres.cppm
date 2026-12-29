// ============================================================================
// gb.middleware.postgres — 中间件头文件合并模块（S6）
// 源：middleware/postgres/db_config.h, middleware/postgres/db_value.h, middleware/postgres/db_result.h, middleware/postgres/db_connection.h, middleware/postgres/db_pool.h, middleware/postgres/pg_connection.h, middleware/postgres/pg_connection_group.h
// ============================================================================
module;
#include <utility>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <libpq-fe.h>
#include <cstdint>
#include <string>
#include <vector>
#include <string_view>
#include <memory>
#include <async_simple/coro/Lazy.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <queue>
#include <cstddef>

export module gb.middleware.postgres;
export import gb.base.define;
export import gb.net.base;
export {
namespace gb
{

enum class DbType : uint8_t
{
    POSTGRESQL
};

/// 数据库连接配置。
struct DbConfig
{
    std::string host     = "127.0.0.1";
    uint16_t    port     = 0;          // 0 = 使用默认端口
    std::string user;
    std::string password;
    std::string database;
    /// 环境 schema（dev/test/prod）。非空时连接串带 options=-csearch_path=<schema>，
    /// 裸表名 SQL 自动落到该 schema；自动重连也带着（TryReconnectOnIo 用 config_ 重建）。
    std::string schema;
    bool        use_ssl  = false;

    int connect_timeout_sec = 5;
    int query_timeout_sec   = 10;

    /// 每个 database 的连接组大小（>=1）。1 = 与旧行为一致的单连接；
    /// 由 PgConnectionGroup 使用，与下面协程版 DbConnectionPool 的参数互不干扰。
    size_t pool_size = 1;

    size_t min_pool_size = 4;
    size_t max_pool_size = 32;

    /// 默认端口：PG=5432
    static uint16_t DefaultPort(DbType /*type*/) noexcept
    {
        return 5432;
    }
};

/// DbConfig → libpq conninfo 的纯映射（不碰网络，可独立单测）。
/// 非空 schema 会写成 options=-csearch_path=<schema>，连接建立即完成 dev/test/prod 隔离；
/// 自动重连复用 config_ 重建连接串，因此也带上同一个 schema。
std::string BuildPgConnString(const DbConfig& cfg);

} // namespace gb

namespace gb
{

/// 数据库字段类型枚举。
enum class DbFieldType : uint8_t
{
    NULL_TYPE,
    BOOL,
    INT8, INT16, INT32, INT64,
    UINT64,
    FLOAT,
    DOUBLE,
    NUMERIC,      // numeric/decimal — 精确精度，以字符串存储
    STRING,       // text/varchar/char/unknown
    BLOB,         // bytea
    DATE,
    TIME,
    TIMESTAMP,    // 不带时区的 timestamp
    TIMESTAMPTZ,  // 带时区的 timestamp
    INTERVAL,
    UUID,
    JSON,         // json / jsonb
    INET,         // inet / cidr
    MACADDR,
    GEOMETRY,     // point/lseg/box/path/polygon/circle/line
    TSVECTOR,     // tsvector / tsquery
    RANGE,        // int4range/int8range/numrange/tsrange/tstzrange/daterange
    PG_LSN,
    XML,
    ARRAY,        // PostgreSQL 数组（文本表示）
    MONEY,
    BIT,          // bit / bit varying
};

/// 返回 DbFieldType 的人类可读名称（用于日志/调试）。
inline const char* DbFieldTypeName(DbFieldType t) noexcept
{
    switch (t) {
        case DbFieldType::NULL_TYPE:   return "NULL";
        case DbFieldType::BOOL:        return "BOOL";
        case DbFieldType::INT8:        return "INT8";
        case DbFieldType::INT16:       return "INT16";
        case DbFieldType::INT32:       return "INT32";
        case DbFieldType::INT64:       return "INT64";
        case DbFieldType::UINT64:      return "UINT64";
        case DbFieldType::FLOAT:       return "FLOAT";
        case DbFieldType::DOUBLE:      return "DOUBLE";
        case DbFieldType::NUMERIC:     return "NUMERIC";
        case DbFieldType::STRING:      return "STRING";
        case DbFieldType::BLOB:        return "BLOB";
        case DbFieldType::DATE:        return "DATE";
        case DbFieldType::TIME:        return "TIME";
        case DbFieldType::TIMESTAMP:   return "TIMESTAMP";
        case DbFieldType::TIMESTAMPTZ: return "TIMESTAMPTZ";
        case DbFieldType::INTERVAL:    return "INTERVAL";
        case DbFieldType::UUID:        return "UUID";
        case DbFieldType::JSON:        return "JSON";
        case DbFieldType::INET:        return "INET";
        case DbFieldType::MACADDR:     return "MACADDR";
        case DbFieldType::GEOMETRY:    return "GEOMETRY";
        case DbFieldType::TSVECTOR:    return "TSVECTOR";
        case DbFieldType::RANGE:       return "RANGE";
        case DbFieldType::PG_LSN:      return "PG_LSN";
        case DbFieldType::XML:         return "XML";
        case DbFieldType::ARRAY:       return "ARRAY";
        case DbFieldType::MONEY:       return "MONEY";
        case DbFieldType::BIT:         return "BIT";
        default:                       return "UNKNOWN";
    }
}

/// 可空字段值——用于参数化查询或结果读取。
class DbValue
{
public:
    DbValue() noexcept : type_(DbFieldType::NULL_TYPE) {}

    // ---- 构造（C++ 值 → DbValue） -----------------------------------------
    explicit DbValue(std::nullptr_t)  noexcept : type_(DbFieldType::NULL_TYPE) {}
    explicit DbValue(bool v)          noexcept : type_(DbFieldType::BOOL),   bool_val_(v) {}
    explicit DbValue(int8_t v)        noexcept : type_(DbFieldType::INT8),   int8_val_(v) {}
    explicit DbValue(int16_t v)       noexcept : type_(DbFieldType::INT16),  int16_val_(v) {}
    explicit DbValue(int32_t v)       noexcept : type_(DbFieldType::INT32),  int32_val_(v) {}
    explicit DbValue(int64_t v)       noexcept : type_(DbFieldType::INT64),  int64_val_(v) {}
    explicit DbValue(uint64_t v)      noexcept : type_(DbFieldType::UINT64), uint64_val_(v) {}
    explicit DbValue(float v)         noexcept : type_(DbFieldType::FLOAT),  float_val_(v) {}
    explicit DbValue(double v)        noexcept : type_(DbFieldType::DOUBLE), double_val_(v) {}
    explicit DbValue(std::string v)   noexcept : type_(DbFieldType::STRING), str_val_(std::move(v)) {}
    explicit DbValue(const char* v)   noexcept : type_(DbFieldType::STRING), str_val_(v) {}
    explicit DbValue(std::string_view v) : type_(DbFieldType::STRING), str_val_(v) {}

    /// 构造一个带特定类型标签的字符串值（用于 DATE/TIME/UUID/JSON 等复杂 PG 类型）。
    /// 内部将值存储在 str_val_ 中，但 type() 返回指定的 type 而非 STRING。
    explicit DbValue(std::string v, DbFieldType type) noexcept
      : type_(type), str_val_(std::move(v)) {}

    // ---- 访问器 -----------------------------------------------------------
    DbFieldType type()  const noexcept { return type_; }
    bool        is_null() const noexcept { return type_ == DbFieldType::NULL_TYPE; }

    bool        as_bool()   const;
    int8_t      as_int8()   const;
    int16_t     as_int16()  const;
    int32_t     as_int32()  const;
    int64_t     as_int64()  const;
    uint64_t    as_uint64() const;
    float       as_float()  const;
    double      as_double() const;
    std::string_view as_string() const;

private:
    DbFieldType type_;

    union {
        bool     bool_val_;
        int8_t   int8_val_;
        int16_t  int16_val_;
        int32_t  int32_val_;
        int64_t  int64_val_;
        uint64_t uint64_val_;
        float    float_val_;
        double   double_val_;
    };
    std::string str_val_;
};

// ---- 内联实现 -------------------------------------------------------------

inline bool DbValue::as_bool() const { return bool_val_; }
inline int8_t DbValue::as_int8() const { return int8_val_; }
inline int16_t DbValue::as_int16() const { return int16_val_; }
inline int32_t DbValue::as_int32() const { return int32_val_; }
inline int64_t DbValue::as_int64() const { return int64_val_; }
inline uint64_t DbValue::as_uint64() const { return uint64_val_; }
inline float DbValue::as_float() const { return float_val_; }
inline double DbValue::as_double() const { return double_val_; }
inline std::string_view DbValue::as_string() const { return str_val_; }

} // namespace gb

namespace gb
{

// ── 错误信息 ---------------------------------------------------------------

/// 数据库操作错误。
struct DbError
{
    int         code = 0;
    std::string message;
};

// ── 字段 -------------------------------------------------------------------

/// 结果集中一个字段的值。
class DbField
{
public:
    DbField() = default;
    DbField(std::string name, DbValue value)
        : name_(std::move(name)), value_(std::move(value)) {}

    const std::string& name()  const noexcept { return name_; }
    const DbValue&     value() const noexcept { return value_; }
    DbFieldType        type()  const noexcept { return value_.type(); }
    bool               is_null() const noexcept { return value_.is_null(); }

    bool        as_bool()   const { return value_.as_bool(); }
    int8_t      as_int8()   const { return value_.as_int8(); }
    int16_t     as_int16()  const { return value_.as_int16(); }
    int32_t     as_int32()  const { return value_.as_int32(); }
    int64_t     as_int64()  const { return value_.as_int64(); }
    uint64_t    as_uint64() const { return value_.as_uint64(); }
    float       as_float()  const { return value_.as_float(); }
    double      as_double() const { return value_.as_double(); }
    std::string_view as_string() const { return value_.as_string(); }

private:
    std::string name_;
    DbValue     value_;
};

// ── 行 ---------------------------------------------------------------------

/// 结果集中的一行。
class DbRow
{
public:
    explicit DbRow(std::vector<DbField> fields) : fields_(std::move(fields)) {}

    size_t              field_count()                 const noexcept { return fields_.size(); }
    const DbField&      operator[](size_t idx)        const { return fields_.at(idx); }
    const DbField&      operator[](std::string_view name) const;

private:
    std::vector<DbField> fields_;
};

// ── 结果集 -----------------------------------------------------------------

/// 查询结果抽象。
///
/// 支持两种模式：
///   1. 行结果集（SELECT）→ has_next() / next() 迭代
///   2. 影响行数（INSERT/UPDATE/DELETE）→ affected_rows() / insert_id()
class DbResult
{
public:
    DbResult() = default;

    /// 创建行结果集。
    static DbResult Rows(std::vector<DbRow> rows, uint32_t col_count)
    {
        DbResult r;
        r.rows_       = std::move(rows);
        r.col_count_  = col_count;
        r.is_ok_      = true;
        return r;
    }

    /// 创建 DML 结果（INSERT/UPDATE/DELETE）。
    static DbResult AffectedRows(uint64_t affected, uint64_t insert_id = 0)
    {
        DbResult r;
        r.affected_   = affected;
        r.insert_id_  = insert_id;
        r.is_ok_      = true;
        return r;
    }

    /// 创建错误结果。
    static DbResult Error(std::string msg, int code = -1)
    {
        DbResult r;
        r.is_ok_     = false;
        r.error_     = DbError{code, std::move(msg)};
        return r;
    }

    // ---- 访问器 -----------------------------------------------------------

    bool     is_ok()          const noexcept { return is_ok_; }
    bool     is_error()       const noexcept { return !is_ok_; }
    const DbError& error()    const noexcept { return error_; }

    /// 影响行数（DML）。
    uint64_t affected_rows()  const noexcept { return affected_; }
    /// 最后插入 ID（INSERT）。
    uint64_t insert_id()      const noexcept { return insert_id_; }

    size_t   rows_count()     const noexcept { return rows_.size(); }
    uint32_t column_count()   const noexcept { return col_count_; }

    /// 是否有下一行。
    bool     has_next()       const noexcept { return row_cursor_ < rows_.size(); }
    /// 获取下一行并推进游标。
    DbRow    next()
    {
        if (row_cursor_ < rows_.size())
            return rows_[row_cursor_++];
        return DbRow({});
    }

private:
    bool         is_ok_     = false;
    DbError      error_;

    uint64_t     affected_  = 0;
    uint64_t     insert_id_ = 0;

    std::vector<DbRow> rows_;
    size_t       row_cursor_ = 0;
    uint32_t     col_count_  = 0;
};

// ---- 内联实现 -------------------------------------------------------------

inline const DbField& DbRow::operator[](std::string_view name) const
{
    for (auto& f : fields_)
        if (f.name() == name)
            return f;
    static DbField s_null;
    return s_null;
}

} // namespace gb

namespace gb
{

/// 异步数据库连接抽象接口。
///
/// 所有数据库操作都返回 async_simple::coro::Lazy<T>，可与项目的 CoRpc
/// 和 WorkerExecutor 无缝配合。
///
/// 实现类：
///   - PgConnection   (common/middleware/postgres/pg_connection.h)
///
class DbConnection : public std::enable_shared_from_this<DbConnection>
{
public:
    virtual ~DbConnection() = default;

    // ── 类型 ──
    virtual DbType type() const noexcept = 0;

    // ── 生命周期 ───────────────────────────────────────────────────────────

    /// 异步连接数据库。返回 true 表示成功。
    virtual async_simple::coro::Lazy<bool> Connect(const DbConfig& cfg) = 0;

    /// 异步关闭连接。
    virtual async_simple::coro::Lazy<void> Close() = 0;

    /// 是否已连接。
    virtual bool IsConnected() const = 0;

    /// 重置连接（断线重连时调用）。
    virtual async_simple::coro::Lazy<bool> Reset() = 0;

    // ── 查询 ───────────────────────────────────────────────────────────────

    /// 执行 SQL 并返回结果集。
    virtual async_simple::coro::Lazy<DbResult> Query(std::string_view sql) = 0;

    /// 参数化查询（防 SQL 注入）。
    /// 参数占位符：PG 用 $1, $2...
    virtual async_simple::coro::Lazy<DbResult> Query(
        std::string_view sql, const std::vector<DbValue>& params) = 0;

    /// 执行 DML（INSERT/UPDATE/DELETE），返回影响行数。
    virtual async_simple::coro::Lazy<uint64_t> Execute(std::string_view sql) = 0;

    // ── 事务 ───────────────────────────────────────────────────────────────

    virtual async_simple::coro::Lazy<void> Begin()   = 0;
    virtual async_simple::coro::Lazy<void> Commit()  = 0;
    virtual async_simple::coro::Lazy<void> Rollback() = 0;

    // ── 工具 ───────────────────────────────────────────────────────────────

    /// 生成 DbConnection 实例的工厂辅助。
    template <typename T, typename... Args>
    static std::shared_ptr<T> Create(Args&&... args)
    {
        return std::make_shared<T>(std::forward<Args>(args)...);
    }
};

/// DbConnection 智能指针。
using DbConnectionPtr = std::shared_ptr<DbConnection>;

} // namespace gb

namespace gb
{

/// 异步数据库连接池。
///
/// 用法：
///   auto pool = DbConnectionPool::Create(io_ctx, cfg);
///   co_await pool->Start();
///   auto conn = co_await pool->Acquire();
///   auto res  = co_await conn->Query("SELECT 1");
///   pool->Release(std::move(conn));
///   // ── 程序退出 ──
///   co_await pool->Stop();
///
/// 连接池运行在自己的 IO 线程上，所有 libpq 操作在该线程同步执行，
/// 通过 async_simple::Promise/Future 将结果桥接回调用者协程。
///
class DbConnectionPool : public std::enable_shared_from_this<DbConnectionPool>
{
public:
    /// 工厂方法。
    /// @param io_ctx  连接池使用的 IO 上下文（应独占一个线程）。
    /// @param cfg     连接配置（含连接池大小参数）。
    static std::shared_ptr<DbConnectionPool> Create(
        Asio::io_context& io_ctx, const DbConfig& cfg);

    ~DbConnectionPool();

    // 禁用拷贝/移动
    DbConnectionPool(const DbConnectionPool&) = delete;
    DbConnectionPool& operator=(const DbConnectionPool&) = delete;

    // ── 生命周期 ───────────────────────────────────────────────────────────

    /// 启动连接池，创建初始连接。
    async_simple::coro::Lazy<bool> Start();

    /// 停止连接池，关闭所有连接。
    async_simple::coro::Lazy<void> Stop();

    // ── 连接获取/归还 ──────────────────────────────────────────────────────

    /// 从池中获取一个连接。若池为空则等待。
    async_simple::coro::Lazy<DbConnectionPtr> Acquire();

    /// 归还连接。连接如果已断开会被丢弃。
    void Release(DbConnectionPtr conn);

    // ── 状态 ───────────────────────────────────────────────────────────────

    size_t IdleCount()      const noexcept { return idle_count_.load(); }
    size_t ActiveCount()    const noexcept { return active_count_.load(); }
    size_t TotalCount()     const noexcept { return total_connections_.load(); }
    bool   IsRunning()      const noexcept { return running_.load(); }

private:
    DbConnectionPool(Asio::io_context& io_ctx, const DbConfig& cfg);

    // ── 内部（所有方法在 IO 线程上串行执行） ──────────────────────────────

    /// 获取连接的原子操作（在 IO 线程上执行）；完成经 done 回调（由协程桥接回投 Worker）。
    void DoAcquire(std::function<void(DbConnectionPtr)> done);

    /// 归还连接的原子操作（在 IO 线程上执行）。
    void DoRelease(DbConnectionPtr conn);

    /// 创建新连接（同步，在 IO 线程上阻塞）。
    DbConnectionPtr CreateConnectionSync();

    /// 心跳检查。
    void StartHeartbeat();
    void OnHeartbeat(const Asio::error_code& ec);

private:
    Asio::io_context&     io_ctx_;

    DbConfig                     config_;
    DbType                       db_type_;

    // ── 连接池状态 ──
    moodycamel::ConcurrentQueue<DbConnectionPtr> idle_;
    std::atomic<size_t>          total_connections_{0};
    std::atomic<size_t>          idle_count_{0};
    std::atomic<size_t>          active_count_{0};
    std::atomic<bool>            running_{false};

    // ── 等待者队列 ──
    struct Waiter {
        std::function<void(DbConnectionPtr)> done;
    };
    moodycamel::ConcurrentQueue<Waiter> waiters_;

    // ── 心跳 ──
    Asio::steady_timer    heartbeat_timer_;
    static constexpr int         HEARTBEAT_INTERVAL_SEC = 30;
};

/// DbConnectionPool 智能指针。
using DbConnectionPoolPtr = std::shared_ptr<DbConnectionPool>;

} // namespace gb

namespace gb
{

/// PostgreSQL 异步连接（libpq 非阻塞模式 + Boost.Asio reactor）。
///
/// 线程安全说明：
///   - 所有异步方法（Connect/Query/Execute）必须在调用者协程上执行，
///     内部会切换到 IO 线程执行 libpq 操作。
///   - 析构函数线程安全。
///
class PgConnection final : public DbConnection
{
public:
    explicit PgConnection(Asio::io_context& io_ctx);
    ~PgConnection() override;

    // 禁用拷贝
    PgConnection(const PgConnection&) = delete;
    PgConnection& operator=(const PgConnection&) = delete;

    // ── DbConnection 接口 ─────────────────────────────────────────────────

    DbType type() const noexcept override { return DbType::POSTGRESQL; }

    /// 启用/禁用断线自动重连（默认关闭）。
    /// 启用后：连接失败或运行中断线时，在后台按指数退避（300ms 起，上限 5s）自动重连。
    void SetAutoReconnect(bool enabled);
    bool IsAutoReconnectEnabled() const { return auto_reconnect_.load(); }

    async_simple::coro::Lazy<bool>          Connect(const DbConfig& cfg) override;
    async_simple::coro::Lazy<void>          Close() override;
    bool                                    IsConnected() const override;
    async_simple::coro::Lazy<bool>          Reset() override;

    // ── 同步接口（供连接池在 IO 线程上使用） ──────────────────────────────

    /// 同步关闭（线程安全）。
    void CloseSync();

    /// 同步连接（在 IO 线程上直接阻塞调用，不经过 Promise/Future）。
    bool ConnectSync(const DbConfig& cfg);

    async_simple::coro::Lazy<DbResult>      Query(std::string_view sql) override;
    async_simple::coro::Lazy<DbResult>      Query(
        std::string_view sql, const std::vector<DbValue>& params) override;
    async_simple::coro::Lazy<uint64_t>      Execute(std::string_view sql) override;

    async_simple::coro::Lazy<void>          Begin() override;
    async_simple::coro::Lazy<void>          Commit() override;
    async_simple::coro::Lazy<void>          Rollback() override;

    // ── 阻塞同步接口（仅供离线工具 / 启动脚本 / 单测等非 Worker 线程）──────
    // 内部调用异步接口并阻塞调用线程等待回调；libpq 操作仍在所属 io_context
    // 线程以非阻塞方式执行。禁止在所属 IO 线程、Worker 帧循环或 Lua 协程中
    // 调用（IO 线程上调用直接返回错误）。未连接 / io_context 已停止时立即
    // 返回错误；调用方需保证 io_context 正在运行；阻塞直到操作完成或连接失败。
    DbResult QuerySync(std::string_view sql);
    DbResult QuerySync(std::string_view sql, const std::vector<DbValue>& params);
    /// 执行 DML：成功时 is_ok() 且 affected_rows() 为影响行数，失败带 error()。
    DbResult ExecuteSync(std::string_view sql);
    bool     BeginSync();
    bool     CommitSync();
    bool     RollbackSync();

    // ── 异步回调 API（供 Lua 桥接使用，基于 libpq 非阻塞模式 + Asio reactor） ──

    /// 异步连接，完成后回调 ok(bool)。
    void AsyncConnect(const DbConfig& cfg, std::function<void(bool)> callback);

    /// 异步关闭，完成后回调。
    void AsyncClose(std::function<void()> callback);

    /// 异步查询，无参数。
    void AsyncQuery(std::string_view sql, std::function<void(DbResult)> callback);

    /// 异步参数化查询。
    void AsyncQuery(std::string_view sql, const std::vector<DbValue>& params,
                    std::function<void(DbResult)> callback);

    /// 异步 DML 执行。
    void AsyncExecute(std::string_view sql, std::function<void(uint64_t)> callback);

    /// 异步 BEGIN。
    void AsyncBegin(std::function<void(bool)> callback);

    /// 异步 COMMIT。
    void AsyncCommit(std::function<void(bool)> callback);

    /// 异步 ROLLBACK。
    void AsyncRollback(std::function<void(bool)> callback);

private:
    // ── 异步管道（libpq 非阻塞模式 + Asio reactor） ──────────────────────

    struct AsyncOp;

    /// 启动一次异步操作（PQsendQuery / PQsendQueryParams）。
    /// send_fn 在 IO 线程上调用，返回 true 表示发送成功。
    void StartSend(std::function<bool(PGconn*)> send_fn,
                   std::function<void(DbResult)> callback);

    /// 继续异步管道：flush → consume → getResult 循环。
    void ContinueOp(std::shared_ptr<AsyncOp> op);

    /// 将 PQsocket() 包装为 Asio tcp::socket（不转移所有权）。
    std::shared_ptr<Asio::ip::tcp::socket> WrapPgSocket();

    /// 完成当前操作，启动队列中下一个。
    void StartNext();

    // ── 自动重连（*OnIo 方法仅允许在连接所属 io_context 线程执行）──
    bool IsOnIoThread() const;
    void ScheduleReconnectOnIo();
    void CancelReconnectOnIo();
    void TryReconnectOnIo();
    void MarkBrokenOnIo();
    /// 更新 connected_ 并同步 gb_pg_connected 指标；返回旧值。
    bool SetConnectedState(bool value);

    /// 将 PGresult 解析为 DbResult。
    static DbResult ParseResult(PGresult* res);
    /// 将 libpq 文本值转为 DbValue。
    static DbValue ToDbValue(const char* value, Oid type_oid);

private:
    static constexpr int kReconnectInitialDelayMs = 300;
    static constexpr int kReconnectMaxDelayMs     = 5000;

    Asio::io_context&           io_ctx_;
    PGconn*                            conn_        = nullptr;
    DbConfig                           config_;
    std::atomic<bool>                  connected_{false};
    std::atomic<bool>                  auto_reconnect_{false};
    std::atomic<bool>                  closed_{false};      // Close/Cleanup 主动关闭后禁止重连
    Asio::steady_timer                 reconnect_timer_;
    bool                               reconnect_pending_{false}; // 仅 IO 线程
    uint32_t                           reconnect_attempt_{0};     // 仅 IO 线程

    /// 操作队列（确保同一连接上串行执行）。
    std::queue<std::shared_ptr<AsyncOp>> pending_ops_;
    /// 当前是否有操作在进行。
    bool                                 op_active_ = false;
};

} // namespace gb

// ============================================================================
// common/middleware/postgres/pg_connection_group.h — 单个 database 的连接组
//
// 形态与 RedisConnectionPool 一致：池不创建/管理 IO 线程，只在一组已经具备
// 「非阻塞 libpq + Asio reactor + pending_ops_ 串行队列 + 自动重连」的
// PgConnection 上做 round-robin 分发。
//
//   - 业务侧：AsyncQuery / AsyncExecute 与 PgConnection 同签名，调用方无感知
//   - 启动期：Primary() 固定第 0 条，DDL / migration 只在它上面串行执行
//   - 事务：Acquire() 返回一条连接由调用方持有，事务期间不会轮换
//
// 连接串统一由调用方用带 schema 的 DbConfig 传入，dev/test/prod 隔离不因
// 连接数变化而改变。
// ============================================================================


namespace gb
{

class PgConnectionGroup final : public std::enable_shared_from_this<PgConnectionGroup>
{
public:
    using ConnectCb = std::function<void(bool ok)>;
    using CloseCb   = std::function<void()>;

    explicit PgConnectionGroup(Asio::io_context& io_ctx);

    /// 建立 n 条连接对象（n<1 时按 1 处理），不发起连接。第 0 条固定为主连接。
    void Init(size_t n);

    size_t Size() const noexcept { return conns_.size(); }
    size_t HealthyCount() const;

    /// 主连接：启动期 DDL / migration 专用，永远返回同一条。
    std::shared_ptr<PgConnection> Primary() const;
    /// 事务用：返回一条健康连接由调用方持有，整个事务期间不参与轮换。
    std::shared_ptr<PgConnection> Acquire();

    /// 只连主连接，完成后回调（回调在 io_context 线程上）。
    void ConnectPrimary(const DbConfig& cfg, ConnectCb cb);
    /// 其余连接并行建连；失败由连接级自动重连自愈，不阻塞启动流程。
    void ConnectRest(const DbConfig& cfg);
    /// 关闭全部连接，全部完成后回调（幂等）。
    void AsyncClose(CloseCb cb);

    // ── 与 PgConnection 同签名的转发 API ──────────────────────────────────
    void AsyncQuery(std::string_view sql, std::function<void(DbResult)> cb);
    void AsyncQuery(std::string_view sql, const std::vector<DbValue>& params,
                    std::function<void(DbResult)> cb);
    void AsyncExecute(std::string_view sql, std::function<void(uint64_t)> cb);

    // ── 阻塞同步接口（仅供非 Worker 线程：离线工具 / 启动脚本 / 单测）──────
    // 内部基于异步接口等待回调；无健康连接 / IO 线程调用 / io_context 已停止
    // 时立即返回错误。禁止在所属 IO 线程或 Worker 帧循环中调用。
    /// 同步只连接主连接（对应 ConnectPrimary），成功返回 true。
    bool     ConnectPrimarySync(const DbConfig& cfg);
    DbResult QuerySync(std::string_view sql);
    DbResult QuerySync(std::string_view sql, const std::vector<DbValue>& params);
    DbResult ExecuteSync(std::string_view sql);

private:
    /// round-robin 选一条健康连接；全断开时返回 nullptr。
    std::shared_ptr<PgConnection> Pick();

    Asio::io_context&                              io_ctx_;
    std::vector<std::shared_ptr<PgConnection>>     conns_;
    std::atomic<size_t>                            next_{0};
};

using PgConnectionGroupPtr = std::shared_ptr<PgConnectionGroup>;

} // namespace gb
} // export
