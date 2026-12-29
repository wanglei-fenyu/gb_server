// ============================================================================
// gb.middleware.etcd — 中间件头文件合并模块（S6）
// 源：middleware/etcd/etcd_manager.h, middleware/etcd/etcd_manager_internal.h, middleware/etcd/service_registry.h, middleware/etcd/service_directory.h
// ============================================================================
module;
#include <cstddef>
#include <source_location>
#include <asio.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <utility>

export module gb.middleware.etcd;
export import gb.base.define;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.net.base;
export {
// etcd-cpp-apiv3 完整类型已在接口 GMF 包含（etcd/Response.hpp、SyncClient.hpp 等），
// 不再重复前置声明，避免模块内声明与全局模块 GMF 声明冲突（C1117）。

namespace gb {

// ── 运行时注入点（Worker 投递由 gb_assembly 启动时注入）──────────────────
// 投递器：接收一个任务并把它调度到目标 Worker/线程执行。
using EtcdPoster = std::function<void(std::function<void()>)>;

struct EtcdRuntimeHooks
{
    /// 取当前线程所属 Worker 的投递器；不在 Worker 线程时返回空。
    std::function<EtcdPoster()> current_poster;
    /// 取默认投递器（主 Worker / 主线程）；保证非空。
    std::function<EtcdPoster()> main_poster;
};

/// 注入运行时钩子（进程启动时调用一次；对象由模块持有，无需调用方保活）。
void SetEtcdRuntimeHooks(EtcdRuntimeHooks hooks);
/// 取当前生效的钩子（未注入时默认当前为空、默认投递器内联执行）。
const EtcdRuntimeHooks& GetEtcdRuntimeHooks();

// ── 错误码 ─────────────────────────────────────────────────────────────
// 对齐 etcd-cpp-apiv3 的 error code（见 etcdv3::action_constants）：
//   0     = 成功
//   5     = gRPC NOT_FOUND（键不存在）
//   100   = key not found（等价的业务码）
//   101   = 比较失败（modify_if / rm_if）
//   105   = 键已存在（add）
//   106   = 操作被取消
// 网络异常在库内映射为 600。

namespace EtcdError
{
constexpr int OK                 = 0;
constexpr int KeyNotFound        = 100;   // 键不存在（get / rm / modify）
constexpr int CompareFailed      = 101;   // modify_if / rm_if 条件不满足
constexpr int KeyAlreadyExists   = 105;   // add 时键已存在
constexpr int Cancelled          = 106;   // 操作被取消
constexpr int Timeout            = -1;    // 超时（暂未使用，保留占位）
constexpr int Disconnected       = -2;    // 未连接 / 已关闭
constexpr int RequestFailed      = -3;    // 通用失败（含 gRPC 网络错误）
constexpr int InvalidArgument    = -4;    // 参数非法
}

// ── EtcdResult ─────────────────────────────────────────────────────────
// EtcdResult<T>     — 单个值：.value 为 T
// EtcdResult<void>  — 仅状态，无值

template<typename... Args>
struct EtcdResult
{
    int error_code{EtcdError::OK};
    using ValueType = std::conditional_t<(sizeof...(Args) == 1),
        std::tuple_element_t<0, std::tuple<Args...>>,
        std::tuple<Args...>>;
    ValueType value{};
};

template<>
struct EtcdResult<void>
{
    int error_code{EtcdError::OK};
};

// ── Watch 事件 ─────────────────────────────────────────────────────────

enum class EtcdEventType : uint8_t
{
    Put    = 0,
    Delete = 1,
    Invalid = 2,
};

struct EtcdWatchEvent
{
    EtcdEventType type{EtcdEventType::Invalid};
    std::string   key;
    std::string   value;
    std::string   prev_value;   // 仅事件携带 prev_kv 时有值（Delete 事件）
};

// watch 回调（在发起 Watch 的 Worker 帧循环执行）：
//   watch_id    — 触发回调的 watch（用于多路监听区分）
//   error_code  — 0 时 events 为增量事件；非 0 表示 watch 结束/出错（events 为空）
using EtcdWatchCallback = std::function<void(int64_t, int, const std::vector<EtcdWatchEvent>&)>;

// ── ETCD 管理器 ───────────────────────────────────────────────────────
//
// 基于 etcd-cpp-apiv3（gRPC），所有阻塞调用均在 EtcdManager 自有的
// asio::thread_pool 上执行（op_pool_，单线程），完成后自动回投到发起
// 调用的 Worker 线程。
//
// ⚠️ 不使用 ThreadPool / ThreadPoolScheduler —— 这两个共享资源预留给
//    游戏业务的重型计算（寻路/批量计算等），中间件使用会互相抢占线程，
//    且阻塞调用会拖垮游戏计算线程。
//
// ⚠️ op_pool_ 单线程（而非多线程）的原因：
//    - KV 操作为低频（服务发现/配置获取），单线程吞吐绰绰有余；
//    - etcd-cpp-apiv3 的 SyncClient 未声明并发安全，单线程天然串行，
//      无需互斥锁（早期 2 线程 + 全局锁方案中，锁把并发压回 1，
//      第二个线程无实际收益，已简化为单线程）。
//    - 共享可变状态仅 token_authenticator（mutable），但仅在启用
//      auth（用户名/密码构造）时才会在 renew_if_expired() 中写 ——
//      当前无 auth 连接下为只读。⚠️ 若未来启用 etcd 认证，必须恢复
//      串行化（重新加锁或将 Watch/KeepAlive 创建也纳入 op 线程）。
//
// 线程模型：
//   - Connect / Disconnect / IsConnected / Shutdown：任意线程（内部加锁）
//   - AsyncPut / AsyncGet / ... 回调：回调在发起调用的 Worker 线程执行
//   - CoroPut / CoroGet / ...：co_await 后在发起协程的 Worker 线程继续
//   - Watch 回调：投递到发起 Watch 的 Worker（非 Worker 线程回退 Main Worker）
//   - Watcher / KeepAlive 对象销毁会 join 内部线程 —— 禁止在 Worker 线程销毁
//     （Shutdown 在 Phase 4 主线程执行）
//
// 并发安全说明：KV op 在 op_pool_ 单线程上执行；Watch/KeepAlive 构造在
// 调用线程执行，二者并发访问 SyncClient 仅触及构造后只读状态（channel
// 为 gRPC 线程安全对象、stubs 构造时一次性初始化、无 auth 时 token 只读），
// 无实际数据竞争。

class EtcdManager : public Singleton<EtcdManager>
{
public:
    EtcdManager() = default;
    ~EtcdManager();

    EtcdManager(const EtcdManager&) = delete;
    EtcdManager& operator=(const EtcdManager&) = delete;

    // ── 连接管理 ─────────────────────────────────────────────────────

    /// 创建 SyncClient（阻塞式建立 gRPC 连接，不等待握手）。
    /// 幂等：已连接到同一 url 时直接返回 0，不重建连接
    /// （多 worker 启动时各自调用 Connect，避免第二次连接拆掉第一次的连接）。
    /// @param url 例如 "http://127.0.0.1:2379"，多端点用 ',' 分隔。
    int  Connect(const std::string& url);
    /// 断开并释放连接。所有 Watch / KeepAlive 一并取消。
    void Disconnect();
    bool IsConnected() const { return connected_.load(std::memory_order_acquire); }
    /// 优雅关闭（Phase 4 调用）：断开连接、取消 Watch / KeepAlive。
    void Shutdown();

    // ── KV 操作（异步回调风格）───────────────────────────────────────
    // 回调在发起调用的 Worker 线程执行。回调首参为错误码（EtcdError）。

    using CbVoid     = std::function<void(int)>;
    using CbString   = std::function<void(int, std::string)>;
    using CbStringVec = std::function<void(int, std::vector<std::string>)>;
    using CbInt      = std::function<void(int, int64_t)>;

    /// 写入键值（不存在则创建，存在则覆盖）。
    void AsyncPut(const std::string& key, const std::string& value, CbVoid cb);
    /// 写入键值并挂载租约（lease_id <= 0 时不挂载）。
    void AsyncPut(const std::string& key, const std::string& value, int64_t lease_id, CbVoid cb);
    /// 创建键，已存在则返回 KeyAlreadyExists。
    void AsyncAdd(const std::string& key, const std::string& value, CbVoid cb);
    /// 修改已存在的键，不存在返回 KeyNotFound。
    void AsyncModify(const std::string& key, const std::string& value, CbVoid cb);
    /// 删除单个键，不存在返回 KeyNotFound。
    void AsyncRm(const std::string& key, CbVoid cb);
    /// 删除前缀子树（recursive=true 删除整个子树；false 仅删除空目录）。
    void AsyncRmdir(const std::string& key, bool recursive, CbVoid cb);
    /// 读取键值，不存在返回 KeyNotFound。
    void AsyncGet(const std::string& key, CbString cb);
    /// 读取前缀下的所有键。
    void AsyncLs(const std::string& key, CbStringVec cb);

    // ── 租约 ─────────────────────────────────────────────────────────

    struct LeaseGrantResult
    {
        int     error_code{EtcdError::OK};
        int64_t lease_id{0};
        int64_t ttl{0};
    };
    using CbLeaseGrant = std::function<void(LeaseGrantResult)>;

    /// 授予新租约。
    void AsyncLeaseGrant(int ttl, CbLeaseGrant cb);
    /// 撤销租约（同时停止该租约的 KeepAlive）。
    void AsyncLeaseRevoke(int64_t lease_id, CbVoid cb);
    /// 授予租约并自动续约（内部 KeepAlive 每 ttl-1 秒续约一次）。
    /// @param keepalive_out 若非空，返回时填入 KeepAlive 句柄（由调用方持有以延长生命周期）
    void AsyncLeaseKeepAlive(int ttl, CbLeaseGrant cb,
                             std::shared_ptr<void>* keepalive_out = nullptr);

    // ── Watch（监听）────────────────────────────────────────────────────────
    // 回调投递到发起 Watch 的 Worker 帧循环（非 Worker 线程回退 Main Worker）。
    // 返回 watch_id（>0 成功，<=0 失败）；CancelWatch 用同一 id 取消。

    int64_t Watch(const std::string& key, bool recursive, EtcdWatchCallback cb);
    int64_t WatchPrefix(const std::string& prefix, EtcdWatchCallback cb);
    void    CancelWatch(int64_t watch_id);

    // ── 协程风格（C++ 协程内使用）────────────────────────────────────
    // 以下方法内部走 Async* + Promise 桥接，co_await 后在 Worker 线程继续。

    async_simple::coro::Lazy<EtcdResult<std::string>> CoroGet(const std::string& key);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroPut(const std::string& key, const std::string& value);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroPut(const std::string& key, const std::string& value, int64_t lease_id);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroAdd(const std::string& key, const std::string& value);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroModify(const std::string& key, const std::string& value);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroRm(const std::string& key);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroRmdir(const std::string& key, bool recursive);
    async_simple::coro::Lazy<EtcdResult<std::vector<std::string>>> CoroLs(const std::string& key);
    async_simple::coro::Lazy<LeaseGrantResult>         CoroLeaseGrant(int ttl);
    async_simple::coro::Lazy<EtcdResult<void>>         CoroLeaseRevoke(int64_t lease_id);

    // ── 原始响应 ─────────────────────────────────────────────────────
    // 底层同步调用的可等待封装（etcd::Response 完整字段）。
    // 需要完整类型时可包含 <etcd/Response.hpp>。

    using RawOpFn = std::function<etcd::Response(etcd::SyncClient&)>;

    /// 在 EtcdManager 自有线程池上执行原始同步操作，返回完整 etcd::Response。
    async_simple::coro::Lazy<etcd::Response> CoroRaw(RawOpFn op);

private:
    using SyncClientPtr = std::shared_ptr<etcd::SyncClient>;

    // 在自有线程池 op_pool_ 上执行阻塞调用；连接不可用时快速失败。
    // 注意：参数一律按值传递——协程在线程池完成后跨线程恢复，
    // 引用参数会指向已销毁的临时对象（UAF，崩在 convert/resp 调用处）。
    async_simple::coro::Lazy<etcd::Response> RunOp(SyncClientPtr client,
                                                   RawOpFn op);

    /// 通用包装：RunOp + 结果转换 → EtcdResult<T>（各 Async* 共用）。
    template<typename T>
    async_simple::coro::Lazy<EtcdResult<T>> RunOpResult(
        SyncClientPtr client,
        RawOpFn op,
        std::function<EtcdResult<T>(const etcd::Response&)> convert);

    static int   MapError(int code);
    static void  FillWatchEvent(const etcd::Response& resp, std::vector<EtcdWatchEvent>& out);

    // Watch 内部结构
    struct WatchCtx
    {
        int64_t                        id{0};
        std::shared_ptr<etcd::Watcher> watcher;
        EtcdWatchCallback              cb;
    };

    SyncClientPtr GetClient();   // 加锁取连接（可能为 null）
    /// 查询已注册的 KeepAlive 句柄（AsyncLeaseKeepAlive 的 keepalive_out 用）。
    std::shared_ptr<void> GetKeepAlive(int64_t lease_id);

private:
    std::shared_ptr<etcd::SyncClient> client_;
    std::string                       connected_url_;   // 当前连接的目标 url（client_mutex_ 保护）
    mutable std::mutex                client_mutex_;
    std::atomic<bool>                 connected_{false};

    // Watch 注册表（回调投递到发起 Worker，注册/注销均在目标 Worker 执行）
    std::mutex                                   watch_mutex_;
    std::unordered_map<int64_t, std::shared_ptr<WatchCtx>> watches_;
    std::atomic<int64_t>                         next_watch_id_{1};

    // KeepAlive 注册表（lease_id -> KeepAlive）
    std::mutex                                              keepalive_mutex_;
    std::unordered_map<int64_t, std::shared_ptr<etcd::KeepAlive>> keepalives_;

    // ── 中间件专用线程池 ─────────────────────────────────────────────
    // etcd 阻塞 gRPC 调用的专用执行器（EtcdManager 私有，1 线程）。
    // 单线程天然串行访问 SyncClient（非线程安全），无需互斥锁。
    // ⚠️ 不使用全局 ThreadPool / ThreadPoolScheduler —— 那是游戏业务
    //    重型计算预留资源，中间件使用会与业务互相抢占线程、且阻塞调用
    //    会拖垮游戏计算线程（用户明确要求中间件禁用）。
    Asio::thread_pool op_pool_{1};
};

}

// EtcdManager 内部实现共享定义（仅 etcd_manager*.cpp 使用，不对外暴露）。





namespace gb {namespace detail
{
// ────────────────────────────────────────────────────────────────────────
// EtcdPoolAwaiter —— 在 EtcdManager 自有线程池上执行阻塞调用，
// 完成后回投到发起调用的 Worker 线程（协程恢复）。
// 与 ThreadPoolAwaiter 语义一致，但绝不使用全局 ThreadPoolScheduler
// （游戏业务重型计算专用，中间件禁用）。
// ────────────────────────────────────────────────────────────────────────

/// Etcd 协程等待的共享状态。
/// 原子双重校验模式：提交任务后先记录 suspend 状态，线程池完成时
/// 若已 suspend 则回投恢复，若尚未 suspend 则标记完成，
/// 由 await_suspend 检查后决定是否挂起。
template <typename T>
class EtcdPoolAwaitState
{
public:
    using TaskFunc = std::function<T()>;

    explicit EtcdPoolAwaitState(TaskFunc task) :
        task_(std::move(task))
    {
    }

    void Bind(std::coroutine_handle<> handle, EtcdPoster poster)
    {
        handle_ = handle;
        poster_ = std::move(poster);
    }

    /// 在 EtcdManager 自有线程池上执行，执行完后回投到发起 Worker。
    void ExecuteOnPool()
    {
        if constexpr (std::is_void_v<T>)
        {
            task_();
        }
        else
        {
            try
            {
                result_.emplace(task_());
            }
            catch (...)
            {
                exception_ = std::current_exception();
            }
        }
        NotifyCompleted();
    }

    /// 在 await_suspend 中调用。返回 true 表示协程需要挂起，
    /// false 表示任务已经完成不需要挂起。
    bool FinishSuspend()
    {
        suspend_finished_.store(true, std::memory_order_release);
        return !completed_.load(std::memory_order_acquire);
    }

    T TakeResult()
    {
        if (exception_)
            std::rethrow_exception(exception_);
        if constexpr (!std::is_void_v<T>)
        {
            return std::move(*result_);
        }
    }

private:
    void NotifyCompleted()
    {
        if (completed_.exchange(true, std::memory_order_acq_rel))
            return; // 已处理过

        if (suspend_finished_.load(std::memory_order_acquire))
        {
            auto h = handle_;
            auto p = std::move(poster_);
            if (p)
                p([h]() { h.resume(); });
            else
                h.resume();
        }
        // 否则: FinishSuspend() 中的 completed_ 检查会发现并返回 false
    }

private:
    TaskFunc                     task_;
    std::optional<T>             result_{};
    std::exception_ptr           exception_{};
    std::coroutine_handle<>      handle_{};
    EtcdPoster                   poster_;
    std::atomic<bool>            suspend_finished_{false};
    std::atomic<bool>            completed_{false};
};

/// Etcd 协程可等待对象。
/// 用法：co_await EtcdPoolAwaiter<T>(op_pool_, lambda)
template <typename T>
struct EtcdPoolAwaiter
{
    using state_type = EtcdPoolAwaitState<T>;

    explicit EtcdPoolAwaiter(Asio::thread_pool& pool, typename state_type::TaskFunc task) :
        pool_(pool),
        state_(std::make_shared<state_type>(std::move(task)))
    {
    }

    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        const auto& hooks  = GetEtcdRuntimeHooks();
        EtcdPoster  poster = hooks.current_poster ? hooks.current_poster() : EtcdPoster{};
        if (!poster)
        {
            gb::log::Warn(std::source_location::current(), "EtcdPoolAwaiter used outside of Worker thread, running inline");
            state_->Bind(handle, EtcdPoster{});
            state_->ExecuteOnPool();
            return false;
        }
        state_->Bind(handle, std::move(poster));
        Asio::post(pool_, [state = state_]() { state->ExecuteOnPool(); });
        return state_->FinishSuspend();
    }

    T await_resume() { return state_->TakeResult(); }

private:
    Asio::thread_pool&           pool_;
    std::shared_ptr<state_type>  state_;
};
} // namespace detail

using detail::EtcdPoolAwaiter;

// ── RunOpResult 模板（Async* 命令共用，需在调用方编译单元可见）──
/// 通用包装：在 EtcdManager 自有线程池上执行 op，成功则 convert(resp)，失败/异常映射错误码。
/// 返回 Lazy<EtcdResult<T>>，在发起 Worker 线程继续。
template<typename T>
async_simple::coro::Lazy<EtcdResult<T>> EtcdManager::RunOpResult(
    SyncClientPtr client,
    RawOpFn op,
    std::function<EtcdResult<T>(const etcd::Response&)> convert)
{
    try
    {
        auto resp = co_await RunOp(client, op);
        if (resp.is_ok())
            co_return convert(resp);
        co_return EtcdResult<T>{MapError(resp.error_code())};
    }
    catch (const std::exception& e)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] op exception: {}", e.what());
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
    catch (...)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] op non-std exception escaped");
        co_return EtcdResult<T>{EtcdError::RequestFailed};
    }
}

}

// ============================================================================
// common/middleware/etcd/service_registry.h — 结构化服务注册与发现缓存
//
// etcd 键约定（与 Go 侧 internal/common/etcdclient/registry.go 共用同一契约）：
//   /<cluster>/services/<name>/<instance>            → ServiceInstance JSON（必有）
//   /<cluster>/groups/<group>/<name>/<instance>      → 同上（仅 game/gateway：group >= 0 时附加，便于按组发现）
// cluster 由单一环境变量 GB_CLUSTER 驱动（config.yml 的 cluster），Windows / Linux 各用各的命名空间。
//   group 由进程启动参数 -g 指定（默认 1），不再从 config.yml groups 段读。
// 注册值由 C++ / Go 共用：字段名/顺序与本结构一致，C++ glaze 与 Go encoding/json
// 都写出全部 11 个字段（不省略空值），保证任一侧都能解码另一侧写出的值。
// 字段填充规则（两侧一致）：地址一律 <advertise_ip>:<port>，按 service_types.kinds
// 填对应的 tcp_addr / kcp_addr / http_addr / admin_addr，没有该类端点就留空串；Go 无独立
// admin 端口时 admin_addr 与 http_addr 同值；capacity 仅 game 填 capacity_per_game，
// weight 仅 game 填启动参数 -w（默认 1），其它服务为 0；load 仅 game 上报。
//
// 分层：键/JSON/缓存是纯逻辑（可单测）；ServiceRegistry 只负责用 EtcdManager
// 发起 lease + keepalive + put，不承载业务。
// ============================================================================

// glaze 反射要求外部链接（与 db_server 的 LoginBody 一致），故放全局命名空间。
struct GbServiceInstance
{
    std::string service;
    int         app_type{0};
    int         instance{0};
    int         group{0};
    std::string tcp_addr;
    std::string kcp_addr;
    std::string http_addr;
    std::string admin_addr;
    int         load{0};
    int         capacity{0};
    int         weight{0};
};

namespace gb
{

using ServiceInstance = ::GbServiceInstance;

/// 集群内服务主键前缀：/<cluster>/services/
std::string ServiceKeyPrefix(const std::string& cluster);
/// 集群内分组键前缀：/<cluster>/groups/
std::string GroupKeyPrefix(const std::string& cluster);

std::string ServiceKey(const std::string& cluster, const std::string& service, int instance);
/// 按服务发现全部实例（不限组）的 watch 前缀：/<cluster>/services/<service>/
std::string ServicePrefix(const std::string& cluster, const std::string& service);
std::string GroupKey(const std::string& cluster, int group, const std::string& service, int instance);
/// 按组发现某服务的 watch 前缀：/<cluster>/groups/<group>/<service>/
std::string GroupServicePrefix(const std::string& cluster, int group, const std::string& service);

/// 本实例需要写入的键：主键必有，group >= 0 时附加组键；group < 0 表示未分组，
/// 不写组键以免产生 /<cluster>/groups/-1/... 脏键。与 Go InstanceKeys 语义一致。
std::vector<std::string> RegistrationKeys(const std::string& cluster, const ServiceInstance& inst);

bool EncodeServiceInstance(const ServiceInstance& in, std::string& out);
bool DecodeServiceInstance(const std::string& json, ServiceInstance& out);

/// 发现缓存：接收 etcd watch 的 put/delete 事件，维护内存快照。
/// 纯逻辑、单线程调用（由发起 Watch 的 Worker 帧循环驱动），无锁、可单测。
class RegistryCache
{
public:
    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);
    void Clear();

    /// 同组且健康的 game 实例（按 group/instance 排序）。
    std::vector<ServiceInstance> HealthyGames(int group) const;
    /// 同组且健康的 gateway 实例。
    std::vector<ServiceInstance> HealthyGateways(int group) const;
    std::vector<ServiceInstance> All() const;
    std::size_t                  Size() const { return entries_.size(); }

private:
    std::vector<std::pair<std::string, ServiceInstance>> entries_;
};

/// 服务注册器：Connect → lease+keepalive → put 结构化 value。
/// 回调由 EtcdManager 在发起调用的 Worker 线程执行；失败写日志并返回 false。
class ServiceRegistry
{
public:
    struct Options
    {
        std::string etcd_url;
        int         ttl_sec{10};
        /// 集群标识（GB_CLUSTER）：决定注册键前缀 /<cluster>/...
        std::string cluster;
    };

    ~ServiceRegistry();

    /// 连接 etcd 并申请租约（同步等待回调结果，带超时兜底）。
    bool Start(const Options& opts, std::string& err);
    /// 注册/更新一个实例（写主键 + 组键，均挂同一 lease）。
    bool Register(const ServiceInstance& inst, std::string& err);
    /// 更新负载字段（load/capacity），复用已注册实例的其他字段。
    bool UpdateLoad(int load, int capacity, std::string& err);
    /// 撤销租约，键由 lease 到期自动删除。
    void Stop();

    bool        Started() const { return started_; }
    int64_t     LeaseId() const { return lease_id_; }
    const ServiceInstance& Local() const { return local_; }

private:
    bool WriteKeys(std::string& err);

    bool        started_{false};
    int64_t     lease_id_{0};
    std::string etcd_url_;
    std::string cluster_;
    ServiceInstance local_;
    std::shared_ptr<void> keepalive_;
};

} // namespace gb

// ============================================================================
// common/middleware/etcd/service_directory.h — 线程安全的 etcd 服务目录快照
//
// 与 gateway 的 GameDiscovery 同一套拉取流程：先 WatchPrefix，再 AsyncLs
// 补齐存量（每个 key 再 AsyncGet），之后 PUT / DELETE 事件增量合入。
// 区别在于本类是通用的：消费方（game 选同组 gate、db 选最闲 game）分布在
// 多个逻辑 Worker 线程，因此快照读写加锁，任意 Worker 可并发读 Instances()。
//
// 线程模型：
//   - Start / Stop / watch 回调：必须在同一个 Worker 线程（由 shard 0 驱动）
//   - Instances()：任意线程可调用（持锁拷贝快照）
//   - Stop 需在所有 Worker 线程退出后（OnCleanup）调用，与 gateway 一致
// ============================================================================


namespace gb
{

class ServiceDirectory
{
public:
    explicit ServiceDirectory(std::string prefix);
    ~ServiceDirectory();

    /// 建立 watch 并拉取一次全量；失败返回 false 并填 err。
    bool Start(std::string& err);
    /// 取消 watch 并清空快照；幂等。
    void Stop();

    const std::string& Prefix() const { return prefix_; }
    bool               Started() const { return started_; }

    /// 当前存活实例快照（按 group / service / instance 排序）。
    std::vector<ServiceInstance> Instances() const;
    /// 按服务名过滤；group < 0 表示不限组，否则只保留该组。
    std::vector<ServiceInstance> Instances(const std::string& service, int group = -1) const;

    /// 直接应用事件（与 etcd watch 等价；单测与手动刷新用，线程安全）。
    void ApplyPut(const std::string& key, const std::string& value);
    void ApplyDelete(const std::string& key);

private:
    void OnListed(int ec, std::vector<std::string> keys);
    void OnValue(const std::string& key, int ec, std::string value);
    void OnWatch(int64_t watch_id, int ec, const std::vector<EtcdWatchEvent>& events);
    /// 调用方已持有 mutex_：把 cache_ 重建为排好序的 snapshot_。
    void RebuildLocked();

    std::string                   prefix_;
    RegistryCache                 cache_;
    mutable std::mutex            mutex_;
    std::vector<ServiceInstance>  snapshot_;
    int64_t                       watch_id_{-1};
    bool                          started_{false};
};

} // namespace gb
} // export
