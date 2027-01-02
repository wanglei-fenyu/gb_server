// ============================================================================
// gb.middleware.redis : connection — RedisConnection（hiredis 异步 + asio reactor）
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
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>

export module gb.middleware.redis : connection;
import gb.base.define;
import gb.base.log;
import gb.net.base;
import :config;
import :value;
export {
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

    /// 停服阶段 4 专用：标记所属 IO 线程已停止（调用方保证该 io_context 已无运行线程）。
    /// 析构时跳过 IO 线程屏障并直接释放 hiredis 上下文/socket，避免无 IO 线程时白等超时。
    void ReleaseOnStoppedIo();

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
    /// ReleaseOnStoppedIo() 置位：析构线程即唯一访问者，无需再向 io_context 投递屏障。
    std::atomic<bool>                                                 io_stopped_for_release_{false};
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
} // export
