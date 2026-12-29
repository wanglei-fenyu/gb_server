// ============================================================================
// gb.middleware.redis — 中间件头文件合并模块（S6）
// 源：middleware/redis/redis_config.h, middleware/redis/redis_config_loader.h, middleware/redis/redis_value.h, middleware/redis/redis_connection.h, middleware/redis/redis_pool.h, middleware/redis/slice_directory.h
// ============================================================================
module;
#include <future>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <memory>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>

export module gb.middleware.redis;
export import gb.base.define;
export import gb.base.log;
export import gb.net.base;
export {
/// Redis 连接配置。
struct RedisConfig {
    std::string host         = "127.0.0.1";
    uint16_t    port         = 6379;
    std::string password;
    int         db_index     = 0;      ///< 选库编号，-1 表示不执行 SELECT
    int         pool_size    = 4;      ///< 连接池大小
    int         timeout_ms   = 5000;   ///< 读写超时（毫秒）
};

// ============================================================================
// common/middleware/redis/redis_config_loader.h — config.yml redis: 段加载
//
// 谁需要连 Redis 谁调用（db 的会话/花名册池、game 的片归属目录池），
// 避免每个服务各写一份解析规则。只读 ConfigLoader，不触碰网络。
// ============================================================================


namespace gb
{

/// 从 config.yml 的 redis: 段加载并校验配置；失败返回 false 并填 err。
bool LoadRedisConfig(RedisConfig& cfg, std::string& err);

} // namespace gb

/// Redis 错误（替代 boost::system::error_code）。
/// code == 0 表示成功；非 0 表示失败。
struct RedisError
{
    int         code{0};
    std::string message;

    bool ok() const { return code == 0; }

    /// 对齐 boost::system::error_code 语义：true 表示出错。
    explicit operator bool() const { return code != 0; }
};

/// Redis 返回值（值树）。
///
/// 由 hiredis redisReply 同步拷贝而来，回调返回后即可安全持有。
/// 约定：
///   - is_nil()   表示 RESP NIL（key 不存在、LPop 空列表等）
///   - is_error() 表示 RESP ERROR 回复（命令本身报错）
///   - 传输层/连接错误通过回调的 RedisError 参数传递，不在此树内
class RedisValue
{
public:
    enum class Type : uint8_t
    {
        Nil = 0,
        Bool,
        Int,
        Double,
        Str,
        Array,
        Map,
        Error,
    };

    Type type{Type::Nil};

    bool                                            bool_val{false};
    int64_t                                         int_val{0};
    double                                          dbl_val{0.0};
    std::string                                     str_val;
    std::shared_ptr<std::vector<RedisValue>>              array_val;
    std::shared_ptr<std::vector<std::pair<std::string, RedisValue>>> map_val;
    std::string                                     error_msg;   ///< type == Error 时的错误信息

    // ── 工厂 ──
    static RedisValue MakeNil() { return {}; }
    static RedisValue MakeBool(bool v)
    {
        RedisValue r;
        r.type     = Type::Bool;
        r.bool_val = v;
        return r;
    }
    static RedisValue MakeInt(int64_t v)
    {
        RedisValue r;
        r.type    = Type::Int;
        r.int_val = v;
        return r;
    }
    static RedisValue MakeDouble(double v)
    {
        RedisValue r;
        r.type    = Type::Double;
        r.dbl_val = v;
        return r;
    }
    static RedisValue MakeStr(std::string v)
    {
        RedisValue r;
        r.type    = Type::Str;
        r.str_val = std::move(v);
        return r;
    }
    static RedisValue MakeArray(std::shared_ptr<std::vector<RedisValue>> v)
    {
        RedisValue r;
        r.type      = Type::Array;
        r.array_val = v;
        return r;
    }
    static RedisValue MakeMap(std::shared_ptr<std::vector<std::pair<std::string, RedisValue>>> v)
    {
        RedisValue r;
        r.type    = Type::Map;
        r.map_val = v;
        return r;
    }
    static RedisValue MakeError(std::string msg)
    {
        RedisValue r;
        r.type      = Type::Error;
        r.error_msg = std::move(msg);
        return r;
    }

    // ── 查询 ──
    bool is_nil() const { return type == Type::Nil; }
    bool is_error() const { return type == Type::Error; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_int() const { return type == Type::Int; }
    bool is_double() const { return type == Type::Double; }
    bool is_str() const { return type == Type::Str; }
    bool is_array() const { return type == Type::Array; }
    bool is_map() const { return type == Type::Map; }

    /// 有值（非 nil 且非 error）。
    bool has_value() const { return type != Type::Nil && type != Type::Error; }

    /// 若本值为 RESP ERROR，返回对应 RedisError（否则返回成功 RedisError）。
    RedisError err() const
    {
        if (is_error())
            return RedisError{-1, error_msg};
        return RedisError{};
    }

    // ── 取值（类型不匹配时 LOG_ERROR 并返回默认值）──
    std::string as_str() const;
    int64_t     as_int() const;
    double      as_double() const;
    bool        as_bool() const;
    std::vector<std::string>                    as_str_array() const;
    std::vector<std::pair<std::string, double>> as_pairs() const;

    /// 从 hiredis 回复同步拷贝（reply 必须非空）。
    static RedisValue FromReply(const redisReply* reply);
};

// ── 跨平台 IO 句柄 ──
// hiredis 事件循环桥接到 boost::asio reactor：
//   POSIX：posix::stream_descriptor 直接包装 socket fd；
//   Windows：boost::asio 不提供 posix 命名空间，等价物为 ip::tcp::socket
//   （assign 原生句柄 + async_wait，内部走 select reactor）。
#if defined(_WIN32)
    using RedisIoHandle = Asio::ip::tcp::socket;
#else
    using RedisIoHandle = Asio::posix::stream_descriptor;
#endif

/// 将 hiredis 的 socket fd 绑定到 asio IO 句柄（平台差异封装）。
inline void RedisAssignHandle(RedisIoHandle& h, int fd)
{
#if defined(_WIN32)
    h.assign(Asio::ip::tcp::v4(),
             static_cast<RedisIoHandle::native_handle_type>(fd));
#else
    h.assign(fd);
#endif
}

/// Redis 连接封装（hiredis 异步 API + boost::asio reactor 适配）。
///
/// 所有 API 默认非阻塞——回调 API（AsyncXxx）或协程 API（CoXxx）；
/// 另提供阻塞同步接口（SyncXxx，仅供离线工具 / 启动脚本 / 单测等非 Worker 线程）。
///
/// 回调签名约定：
///   所有回调在 Redis IO 线程上执行。若需回到 Worker 线程，请使用 Worker::Post。
///   cb(err)         — 无返回值的操作
///   cb(err, value)  — 有返回值的操作
///
/// 协程约定：
///   协程方法返回 async_simple::coro::Lazy<T>，可在 Worker 线程 co_await。
///   内部自动桥接 IO 线程，恢复时回到原调用线程的执行器。
///
/// io_context 由调用者（连接池）提供，RedisConnection 不创建线程。
/// io_context 应该由 IoServicePool 中的某个 IoWorker 运行。
///
class RedisConnection
{
public:
    explicit RedisConnection(Asio::io_context& io_ctx);
    ~RedisConnection();

    RedisConnection(const RedisConnection&) = delete;
    RedisConnection& operator=(const RedisConnection&) = delete;

    /// 连接 Redis 服务器（含 AUTH/SELECT/HELLO 3/PING 握手）。返回 true 表示连接成功。
    bool Connect(const RedisConfig& cfg);

    /// 异步连接：不阻塞调用线程，连接完成（或失败）后在 Redis IO 线程回调 on_done。
    void ConnectAsync(const RedisConfig& cfg, std::function<void(bool)> on_done);

    /// 启用/禁用断线自动重连（默认关闭，连接池会启用）。
    /// 启用后：连接失败或发生非预期断线时，按指数退避（200ms 起，上限 5s）在后台自动重连。
    void SetAutoReconnect(bool enabled);
    bool IsAutoReconnectEnabled() const { return auto_reconnect_.load(); }

    /// 断开连接。
    void Disconnect();

    /// 是否已连接。
    bool IsConnected() const { return connected_; }

    const RedisConfig& GetConfig() const { return config_; }

    /// 获取 io_context（用于投递异步任务）。
    Asio::io_context& GetIoContext() { return io_ctx_; }

    // ════════════════════════════════════════════════════════════════════════
    // 异步回调接口
    // 所有回调在 Redis IO 线程上执行
    // 回调约定: cb(RedisError, [value])，RedisError 为真表示出错
    // ════════════════════════════════════════════════════════════════════════

    // ── 类型别名 ──
    using AsyncCb       = std::function<void(RedisError)>;
    using AsyncCbStr    = std::function<void(RedisError, std::string)>;
    using AsyncCbInt    = std::function<void(RedisError, int64_t)>;
    using AsyncCbDouble = std::function<void(RedisError, double)>;
    using AsyncCbBool   = std::function<void(RedisError, bool)>;
    using AsyncCbStrVec = std::function<void(RedisError, std::vector<std::string>)>;
    using AsyncCbPairs  = std::function<void(RedisError, std::vector<std::pair<std::string, double>>)>;

    // ── 键值（KV）──
    void AsyncSet(std::string key, std::string value, AsyncCb cb);
    void AsyncSetEx(std::string key, std::string value, int64_t ttl_seconds, AsyncCb cb);
    void AsyncGet(std::string key, AsyncCbStr cb);
    void AsyncDel(std::string key, AsyncCbInt cb);
    void AsyncExists(std::string key, AsyncCbBool cb);
    void AsyncIncr(std::string key, AsyncCbInt cb);
    void AsyncIncrBy(std::string key, int64_t delta, AsyncCbInt cb);

    // ── 哈希（Hash）──
    void AsyncHSet(std::string key, std::string field, std::string value, AsyncCbInt cb);
    void AsyncHGet(std::string key, std::string field, AsyncCbStr cb);
    void AsyncHDel(std::string key, std::string field, AsyncCbInt cb);
    void AsyncHKeys(std::string key, AsyncCbStrVec cb);
    void AsyncHVals(std::string key, AsyncCbStrVec cb);
    void AsyncHLen(std::string key, AsyncCbInt cb);

    // ── 列表（List）──
    void AsyncLPush(std::string key, std::string value, AsyncCbInt cb);
    void AsyncRPush(std::string key, std::string value, AsyncCbInt cb);
    void AsyncLPop(std::string key, AsyncCbStr cb);
    void AsyncRPop(std::string key, AsyncCbStr cb);
    void AsyncLLen(std::string key, AsyncCbInt cb);

    // ── 有序集合（Sorted Set）──
    void AsyncZAdd(std::string key, double score, std::string member, AsyncCbInt cb);
    void AsyncZRange(std::string key, int64_t start, int64_t stop, bool with_scores, AsyncCbStrVec cb);
    void AsyncZRevRange(std::string key, int64_t start, int64_t stop, bool with_scores, AsyncCbStrVec cb);
    void AsyncZCard(std::string key, AsyncCbInt cb);
    void AsyncZRem(std::string key, std::string member, AsyncCbInt cb);
    void AsyncZScore(std::string key, std::string member, AsyncCbDouble cb);
    void AsyncZRank(std::string key, std::string member, AsyncCbInt cb);
    void AsyncZRevRank(std::string key, std::string member, AsyncCbInt cb);
    void AsyncZCount(std::string key, double min, double max, AsyncCbInt cb);
    void AsyncZIncrBy(std::string key, std::string member, double delta, AsyncCbDouble cb);
    void AsyncZRangeByScore(std::string key, double min, double max, bool with_scores, AsyncCbStrVec cb);
    void AsyncZRevRangeByScore(std::string key, double min, double max, bool with_scores, AsyncCbStrVec cb);
    void AsyncZRemRangeByRank(std::string key, int64_t start, int64_t stop, AsyncCbInt cb);
    void AsyncZRemRangeByScore(std::string key, double min, double max, AsyncCbInt cb);
    void AsyncZRangeWithScores(std::string key, int64_t start, int64_t stop, AsyncCbPairs cb);
    void AsyncZRevRangeWithScores(std::string key, int64_t start, int64_t stop, AsyncCbPairs cb);

    // ── Key 管理 ──
    void AsyncExpire(std::string key, int64_t seconds, AsyncCbBool cb);
    void AsyncTTL(std::string key, AsyncCbInt cb);
    void AsyncPing(AsyncCbBool cb);

    // ── 泛型命令 ──
    using GenericResponse = RedisValue;
    using AsyncCbGeneric  = std::function<void(RedisError, GenericResponse)>;

    void AsyncCall(const std::string& cmd, const std::vector<std::string>& args, AsyncCbGeneric cb);
    void AsyncEval(const std::string& script,
                   const std::vector<std::string>& keys,
                   const std::vector<std::string>& args,
                   AsyncCbGeneric cb);

    // ════════════════════════════════════════════════════════════════════════
    // 同步接口（阻塞调用线程）
    // 供离线工具 / 启动脚本 / 单测等非 Worker 线程使用：阻塞等待命令结果。
    // 内部基于异步接口等待回调，不会阻塞 Redis IO 线程；禁止在 Redis IO 线程、
    // Worker 帧循环或 Lua 协程中调用（IO 线程上调用直接返回错误）。
    // 未连接立即返回 "not connected"；等待超时 max(1000, timeout_ms + 2000) ms。
    // 返回约定：无值命令返回 RedisError；有值命令返回 pair<RedisError, T>。
    // ════════════════════════════════════════════════════════════════════════

    // ── 键值（KV）──
    RedisError                         SyncSet(std::string key, std::string value);
    RedisError                         SyncSetEx(std::string key, std::string value, int64_t ttl_seconds);
    std::pair<RedisError, std::string> SyncGet(std::string key);
    std::pair<RedisError, int64_t>     SyncDel(std::string key);
    std::pair<RedisError, bool>        SyncExists(std::string key);
    std::pair<RedisError, int64_t>     SyncIncr(std::string key);
    std::pair<RedisError, int64_t>     SyncIncrBy(std::string key, int64_t delta);

    // ── 哈希（Hash）──
    std::pair<RedisError, int64_t>                  SyncHSet(std::string key, std::string field, std::string value);
    std::pair<RedisError, std::string>              SyncHGet(std::string key, std::string field);
    std::pair<RedisError, int64_t>                  SyncHDel(std::string key, std::string field);
    std::pair<RedisError, std::vector<std::string>> SyncHKeys(std::string key);
    std::pair<RedisError, std::vector<std::string>> SyncHVals(std::string key);
    std::pair<RedisError, int64_t>                  SyncHLen(std::string key);

    // ── 列表（List）──
    std::pair<RedisError, int64_t>     SyncLPush(std::string key, std::string value);
    std::pair<RedisError, int64_t>     SyncRPush(std::string key, std::string value);
    std::pair<RedisError, std::string> SyncLPop(std::string key);
    std::pair<RedisError, std::string> SyncRPop(std::string key);
    std::pair<RedisError, int64_t>     SyncLLen(std::string key);

    // ── 有序集合（Sorted Set）──
    std::pair<RedisError, int64_t>                  SyncZAdd(std::string key, double score, std::string member);
    std::pair<RedisError, std::vector<std::string>> SyncZRange(std::string key, int64_t start, int64_t stop, bool with_scores);
    std::pair<RedisError, std::vector<std::string>> SyncZRevRange(std::string key, int64_t start, int64_t stop, bool with_scores);
    std::pair<RedisError, int64_t>                  SyncZCard(std::string key);
    std::pair<RedisError, int64_t>                  SyncZRem(std::string key, std::string member);
    std::pair<RedisError, double>                   SyncZScore(std::string key, std::string member);
    std::pair<RedisError, int64_t>                  SyncZRank(std::string key, std::string member);
    std::pair<RedisError, int64_t>                  SyncZRevRank(std::string key, std::string member);
    std::pair<RedisError, int64_t>                  SyncZCount(std::string key, double min, double max);
    std::pair<RedisError, double>                   SyncZIncrBy(std::string key, std::string member, double delta);
    std::pair<RedisError, std::vector<std::string>> SyncZRangeByScore(std::string key, double min, double max, bool with_scores);
    std::pair<RedisError, std::vector<std::string>> SyncZRevRangeByScore(std::string key, double min, double max, bool with_scores);
    std::pair<RedisError, int64_t>                  SyncZRemRangeByRank(std::string key, int64_t start, int64_t stop);
    std::pair<RedisError, int64_t>                  SyncZRemRangeByScore(std::string key, double min, double max);
    std::pair<RedisError, std::vector<std::pair<std::string, double>>>
                                                    SyncZRangeWithScores(std::string key, int64_t start, int64_t stop);
    std::pair<RedisError, std::vector<std::pair<std::string, double>>>
                                                    SyncZRevRangeWithScores(std::string key, int64_t start, int64_t stop);

    // ── Key 管理 ──
    std::pair<RedisError, bool>        SyncExpire(std::string key, int64_t seconds);
    std::pair<RedisError, int64_t>     SyncTTL(std::string key);
    RedisError                         SyncPing();

    // ── 泛型命令 ──
    std::pair<RedisError, RedisValue> SyncCall(const std::string& cmd, const std::vector<std::string>& args);
    std::pair<RedisError, RedisValue> SyncEval(const std::string& script,
                                               const std::vector<std::string>& keys,
                                               const std::vector<std::string>& args);

    // ════════════════════════════════════════════════════════════════════════
    // 协程接口
    // 返回 async_simple::coro::Lazy<T>，可在 Worker 线程上 co_await
    // ════════════════════════════════════════════════════════════════════════

    // ── 键值（KV）──
    async_simple::coro::Lazy<bool>                  CoSet(std::string key, std::string value);
    async_simple::coro::Lazy<bool>                  CoSetEx(std::string key, std::string value, int64_t ttl_seconds);
    async_simple::coro::Lazy<std::string>           CoGet(std::string key);
    async_simple::coro::Lazy<int64_t>               CoDel(std::string key);
    async_simple::coro::Lazy<bool>                  CoExists(std::string key);
    async_simple::coro::Lazy<int64_t>               CoIncr(std::string key);
    async_simple::coro::Lazy<int64_t>               CoIncrBy(std::string key, int64_t delta);

    // ── 哈希（Hash）──
    async_simple::coro::Lazy<int64_t>               CoHSet(std::string key, std::string field, std::string value);
    async_simple::coro::Lazy<std::string>           CoHGet(std::string key, std::string field);
    async_simple::coro::Lazy<int64_t>               CoHDel(std::string key, std::string field);
    async_simple::coro::Lazy<std::vector<std::string>> CoHKeys(std::string key);
    async_simple::coro::Lazy<std::vector<std::string>> CoHVals(std::string key);
    async_simple::coro::Lazy<int64_t>               CoHLen(std::string key);

    // ── 列表（List）──
    async_simple::coro::Lazy<int64_t>               CoLPush(std::string key, std::string value);
    async_simple::coro::Lazy<int64_t>               CoRPush(std::string key, std::string value);
    async_simple::coro::Lazy<std::string>           CoLPop(std::string key);
    async_simple::coro::Lazy<std::string>           CoRPop(std::string key);
    async_simple::coro::Lazy<int64_t>               CoLLen(std::string key);

    // ── 有序集合（Sorted Set）──
    async_simple::coro::Lazy<int64_t>               CoZAdd(std::string key, double score, std::string member);
    async_simple::coro::Lazy<std::vector<std::string>> CoZRange(std::string key, int64_t start, int64_t stop, bool with_scores);
    async_simple::coro::Lazy<std::vector<std::string>> CoZRevRange(std::string key, int64_t start, int64_t stop, bool with_scores);
    async_simple::coro::Lazy<int64_t>               CoZCard(std::string key);
    async_simple::coro::Lazy<int64_t>               CoZRem(std::string key, std::string member);
    async_simple::coro::Lazy<double>                CoZScore(std::string key, std::string member);
    async_simple::coro::Lazy<int64_t>               CoZRank(std::string key, std::string member);
    async_simple::coro::Lazy<int64_t>               CoZRevRank(std::string key, std::string member);
    async_simple::coro::Lazy<int64_t>               CoZCount(std::string key, double min, double max);
    async_simple::coro::Lazy<double>                CoZIncrBy(std::string key, std::string member, double delta);
    async_simple::coro::Lazy<std::vector<std::string>> CoZRangeByScore(std::string key, double min, double max, bool with_scores);
    async_simple::coro::Lazy<std::vector<std::string>> CoZRevRangeByScore(std::string key, double min, double max, bool with_scores);
    async_simple::coro::Lazy<int64_t>               CoZRemRangeByRank(std::string key, int64_t start, int64_t stop);
    async_simple::coro::Lazy<int64_t>               CoZRemRangeByScore(std::string key, double min, double max);
    async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> CoZRangeWithScores(std::string key, int64_t start, int64_t stop);
    async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> CoZRevRangeWithScores(std::string key, int64_t start, int64_t stop);

    // ── Key 管理 ──
    async_simple::coro::Lazy<bool>    CoExpire(std::string key, int64_t seconds);
    async_simple::coro::Lazy<int64_t> CoTTL(std::string key);
    async_simple::coro::Lazy<bool>    CoPing();

    // ════════════════════════════════════════════════════════════════════════
    // 底层异步执行
    // ════════════════════════════════════════════════════════════════════════

    /// 投递一条 Redis 命令（非阻塞）。on_reply 在 Redis IO 线程上执行，
    /// 参数为同步拷贝后的 RedisValue（断开/失败时为 Error 值）。
    void PostCommand(std::vector<std::string> argv, std::function<void(RedisValue)> on_reply);

private:
    // ── 协程辅助：将 AsyncCb 转为 Lazy<bool> ──
    async_simple::coro::Lazy<bool> CbToLazyBool(std::function<void(AsyncCb)> invoker);

    // ── 协程辅助：将 AsyncCbStr 转为 Lazy<std::string> ──
    async_simple::coro::Lazy<std::string> CbToLazyStr(std::function<void(AsyncCbStr)> invoker);

    // ── 协程辅助：将 AsyncCbInt 转为 Lazy<int64_t> ──
    async_simple::coro::Lazy<int64_t> CbToLazyInt(std::function<void(AsyncCbInt)> invoker);

    // ── 协程辅助：将 AsyncCbDouble 转为 Lazy<double> ──
    async_simple::coro::Lazy<double> CbToLazyDouble(std::function<void(AsyncCbDouble)> invoker);

    // ── 协程辅助：将 AsyncCbBool 转为 Lazy<bool> ──
    async_simple::coro::Lazy<bool> CbToLazyBoolCb(std::function<void(AsyncCbBool)> invoker);

    // ── 协程辅助：将 AsyncCbStrVec 转为 Lazy<vector<string>> ──
    async_simple::coro::Lazy<std::vector<std::string>> CbToLazyStrVec(std::function<void(AsyncCbStrVec)> invoker);

    // ── 协程辅助：将 AsyncCbPairs 转为 Lazy<vector<pair<string, double>>> ──
    async_simple::coro::Lazy<std::vector<std::pair<std::string, double>>> CbToLazyPairs(std::function<void(AsyncCbPairs)> invoker);

    // ── hiredis 事件回调（静态 thunk，经 ev.data 回到本对象）──
    static void EvAddRead(void* privdata);
    static void EvDelRead(void* privdata);
    static void EvAddWrite(void* privdata);
    static void EvDelWrite(void* privdata);
    static void EvCleanup(void* privdata);
    static void EvConnect(const redisAsyncContext* ac, int status);
    static void EvDisconnect(const redisAsyncContext* ac, int status);
    static void CommandCallback(redisAsyncContext* ac, void* r, void* privdata);

    void OnAddRead();
    void OnDelRead();
    void OnAddWrite();
    void OnDelWrite();
    void OnCleanupEv();
    void OnConnectStatus(const redisAsyncContext* ac, int status);
    void OnDisconnectStatus(const redisAsyncContext* ac, int status);
    /// 更新 connected_ 并同步 gb_redis_connected 指标；返回旧值。
    bool SetConnectedState(bool value);

    // ── 连接握手链（AUTH → SELECT → HELLO 3 → PING）──
    // 实现分布在多个 .cpp（生命周期 / reactor），故在此给出完整定义。
    struct ConnectChain
    {
        std::promise<bool>        promise;
        std::atomic<bool>         done{false};
        int                       step{0};
        std::function<void(bool)> on_done;
    };
    struct LifeToken
    {
        std::atomic<bool> alive{true};
    };
    void StartConnectChain(const std::shared_ptr<ConnectChain>& chain);
    void OnConnectStep(const std::shared_ptr<ConnectChain>& chain, RedisValue v);
    void CompleteConnectChain(const std::shared_ptr<ConnectChain>& chain, bool ok, bool allow_reconnect = true);
    void PostCommandOnIo(uint64_t id, std::vector<std::string> argv, std::function<void(RedisValue)> on_reply);
    void FailConnect();
    void DisconnectInternal();

    // ── 自动重连（以下 *OnIo 方法只在连接所属 io_context 线程执行）──
    void MaybeScheduleReconnectOnIo();
    void TryReconnectOnIo();
    void CancelReconnectOnIo();
    void OnSocketError(const char* reason);

private:
    static constexpr int kReconnectInitialDelayMs = 200;
    static constexpr int kReconnectMaxDelayMs     = 5000;

    Asio::io_context&                                        io_ctx_;
    redisAsyncContext*                                                async_ctx_{nullptr};
    RedisIoHandle                                                     descriptor_;
    Asio::steady_timer                                                reconnect_timer_;
    std::atomic<bool>                                                 connected_{false};
    std::atomic<bool>                                                 ctx_alive_{false};
    std::atomic<bool>                                                 auto_reconnect_{false};
    std::atomic<bool>                                                 manual_close_{false}; // Disconnect() 主动断开，禁止重连
    bool                                                              reconnect_pending_{false}; // 仅 IO 线程
    uint32_t                                                          reconnect_attempt_{0};     // 仅 IO 线程
    /// 连接纪元：每次建连/断连自增。异步等待回调捕获旧纪元，避免上一连接的
    /// operation_aborted 回调在新连接已重新 ctx_alive_=true 时误杀新连接。
    uint64_t                                                          io_epoch_{0};              // 仅 IO 线程
    bool                                                              read_requested_{false};
    bool                                                              write_requested_{false};
    bool                                                              read_in_progress_{false};
    bool                                                              write_in_progress_{false};
    RedisConfig                                                       config_;
    std::shared_ptr<ConnectChain>                                     connect_state_;
    /// 每个命令独立回调：key 为自增命令 id，仅由 Redis IO 线程读写
    std::unordered_map<uint64_t, std::function<void(RedisValue)>>    pending_cbs_;
    std::atomic<uint64_t>                                             next_cmd_id_{0};
    /// 生命周期令牌：异步投递的 lambda 捕获它，对象析构后不再解引用 this
    std::shared_ptr<LifeToken>                                        life_;
};

/// Redis 连接池（线程安全，round-robin）。
///
/// 使用方式：
/// @code
///   RedisConnectionPool pool(io_ctx);
///   pool.Init(config);
///   auto* conn = pool.GetConnection();
///   conn->AsyncSet("key", "value", cb);
/// @endcode
///
/// io_context 应由 IoServicePool 中的 IoWorker 运行。
/// 连接池不创建或管理 io_context 线程。
///
class RedisConnectionPool
{
public:
    explicit RedisConnectionPool(Asio::io_context& io_ctx);
    ~RedisConnectionPool();

    // 禁用拷贝
    RedisConnectionPool(const RedisConnectionPool&) = delete;
    RedisConnectionPool& operator=(const RedisConnectionPool&) = delete;

    /// 初始化连接池（同步建立全部连接）。创建 pool_size 条连接并全部尝试连接。
    /// 每条连接启用自动重连：失败/断线后在后台指数退避重试直到连上。
    /// @return true 表示至少有一条连接立即连接成功（失败时池仍会在后台自愈）。
    bool Init(const RedisConfig& cfg);

    /// 异步初始化连接池：立即返回，每条连接后台建连，失败自动重试（GetConnection 仅在已连接时返回）。
    void InitAsync(const RedisConfig& cfg);

    /// 关闭所有连接并清空池。
    void CloseAll();

    /// 获取一条连接（round-robin）。
    /// @return 有效连接指针，或 nullptr（池为空 / 所有连接断开）。
    RedisConnection* GetConnection();

    /// 检查连接池状态。
    bool IsHealthy() const;

    /// 返回连接总数。
    int Size() const { return static_cast<int>(connections_.size()); }

    /// 返回健康（已连接）的连接数。
    int CountHealthy() const;

private:
    Asio::io_context&                           io_ctx_;
    std::vector<std::unique_ptr<RedisConnection>> connections_;
    mutable std::recursive_mutex                  connections_mutex_;
    std::atomic<size_t>                           next_index_{0};
    RedisConfig                                   config_;
};

// ============================================================================
// common/middleware/redis/slice_directory.h — 片归属契约（纯逻辑，无缓存）
//
// 归属表存在 Redis 单个 hash `<cluster>:slices`：field 是十进制 slice_id，value 是
// SliceRoute JSON。读写都只经 db 代理完成（game 发逻辑主题 db.req / slice.resolve，
// db 在一条 Lua 里 HSETNX 首次登记并直接返回权威归属），不再发 pub/sub 通知，
// 也不在 game 侧维护本地快照——每次进场景/切图现查一次，见 server/db_server/scene_store.*。
//
// 本文件只放跨服务共用的纯逻辑（片 ID 位域、field 编解码、归属记录 JSON、
// 首次分配候选取模），不碰 Redis/网络，便于单测。
//
// 片（Slice）是场景的聚合根：大世界区域、副本、房间、一场对局都各是一片，
// 客户端带上自己的片 ID（房间 ID / 区域 ID / 副本 ID）请求进入，
// 服务器按片归属表查出托管该片的 scene 实例与 KCP 地址。
//
// 与 Worker 分片（common/worker/sharding.h 的 shard）严格区分：
//   - Slice：业务片，全局唯一 slice_id，一个 scene 进程可托管任意多个片；
//   - shard：进程内逻辑 Worker 槽位，同片玩家同线程；
//   - 「片 ID → Worker」的实例内映射是 scene 进程专属状态，见
//     server/scene_server/slice_worker_table.h，不放在公共层。
// ============================================================================

/// 片归属记录（Redis hash `<cluster>:slices` 某个 field 的值）。
/// glaze 反射要求全局命名空间 + 外部链接，与 GbServiceInstance 一致。
struct SliceRoute
{
    uint64_t    slice_id{0};
    int         scene_instance{0};
    std::string kcp_addr;
    uint64_t    epoch{0};
};

namespace gb
{

/// 片类型（与 resource/proto/msg.proto 的 EnterSceneReq.slice_type 一致）。
enum class SliceType : uint32_t
{
    Unknown     = 0,
    WorldRegion = 1, ///< 大世界的一个区域
    Dungeon     = 2, ///< 副本
    Room        = 3, ///< 房间
    Match       = 4, ///< 一场对局
};

/// 片 ID 位域：高 8b 类型 | 中 20b 玩法/世界 | 低 36b 区域坐标或实例号。
/// 只是编码建议，服务器不强制客户端按此生成；寻址一律按完整 slice_id 查归属表。
struct SliceId
{
    static constexpr int      kTypeBits  = 8;
    static constexpr int      kScopeBits = 20;
    static constexpr int      kLocalBits = 36;
    static constexpr uint64_t kScopeMask = (uint64_t{1} << kScopeBits) - 1;
    static constexpr uint64_t kLocalMask = (uint64_t{1} << kLocalBits) - 1;

    static uint64_t  Compose(SliceType type, uint64_t scope, uint64_t local);
    static SliceType TypeOf(uint64_t id);
    static uint64_t  ScopeOf(uint64_t id);
    static uint64_t  LocalOf(uint64_t id);
    /// 0 保留给「尚未进入任何片」；类型未知但 ID 非零也允许（外部 ID 体系直接透传）。
    static bool      IsValid(uint64_t id) { return id != 0; }
    static bool      IsKnownType(uint32_t type);
};

/// 一台可托管片的在线 scene 实例（由服务目录筛出带 KCP 地址的 scene）。
struct SceneCandidate
{
    int         instance{0};
    std::string kcp_addr;
};

class SliceDirectory
{
public:
    /// 全部片归属共用的 Redis hash 键：`<cluster>:slices`（db 侧经 SceneStore 读写）。
    static std::string HashKey(const std::string& cluster);

    /// 十进制片 ID 作 hash field，日志与 redis-cli 里都直观可读。
    static std::string Field(uint64_t slice_id);
    /// 从 field 反解片 ID；非法或 0 返回 0。
    static uint64_t    SliceIdFromField(const std::string& field);

    static bool Encode(const SliceRoute& in, std::string& out);
    static bool Decode(const std::string& json, SliceRoute& out);

    /// 首次分配：按 slice_id 固定取模选一台在线 scene，实例增减不改动已登记归属。
    /// 返回候选下标，候选为空返回 -1。
    static int  PickIndex(uint64_t slice_id, const std::vector<SceneCandidate>& candidates);
    /// 从候选里取指定下标的实例；越界返回空指针。
    static const SceneCandidate* At(const std::vector<SceneCandidate>& candidates, int index);
};

} // namespace gb
} // export
