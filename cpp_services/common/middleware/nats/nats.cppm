// ============================================================================
// gb.middleware.nats — 中间件头文件合并模块（S6）
// 源：middleware/nats/nats_manager.h, middleware/nats/nats_shard_dispatch.h, middleware/nats/nats_manager_internal.h
// ============================================================================
module;
#include <asio.hpp>
#include <nats/nats.h>
#include <array>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <tuple>
#include <type_traits>
#include <string>
#include <vector>
#include <cstdint>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>

export module gb.middleware.nats;
export import gb.base.log;
export import gb.base.metrics;
export import gb.base.misc;
export import gb.base.msgpack;
export import gb.base.timer;
export import gb.base.trace;
export import gb.net.io;
export namespace google::protobuf { class Message; }
export {
struct __natsConnection;
struct __natsOptions;
struct __natsSubscription;
struct __natsMsg;
typedef struct __natsConnection natsConnection;
typedef struct __natsOptions natsOptions;
typedef struct __natsSubscription natsSubscription;
typedef struct __natsMsg natsMsg;

namespace gb {
namespace detail
{
/// 把 protobuf Message 的成员调用包进依赖参数的模板，避免接口单元在
/// google::protobuf::Message 仅有前置声明时对它做非依赖成员查找
/// （MSVC 对 message.h 放接口 GMF 会 C1001；消费方 TU 经 prelude 有完整定义）。
template<typename Msg>
inline bool ProtoSerializeToString(const Msg& msg, std::string& out)
{
    return msg.SerializeToString(&out);
}
} // namespace detail

// ── 分片槽位约定 ─────────────────────────────────────────────────────
// 原 worker/sharding.h 的 kMaxWorkerSlots（0 = 主线程槽位，1..64 = Normal Worker
// 槽位）。中间件不依赖 runtime 头，这里独立导出同一数值，保持与 Worker 分片一致。
inline constexpr size_t NatsMaxWorkerSlots = 65;

// ── 运行时注入点（Worker / 定时器由 gb_assembly 启动时注入）─────────────
// 中间件只做协议与调度策略，不直接依赖 Worker/NetworkManager/TimerManager。
// 未注入时按「无 Worker 单测环境」语义工作：当前下标 0、内联投递、不注册超时。
struct NatsRuntimeHooks
{
    /// 当前线程所属 Worker 下标（0 = 主线程 / 未归属）。
    std::function<size_t()> current_worker_index;
    /// Normal Worker 数量（0 表示单 Worker / 单测环境）。
    std::function<size_t()> normal_worker_count;
    /// 把任务投递到指定 Worker 下标线程（0 = 主线程）。
    std::function<bool(size_t, std::function<void()>)> post_to_worker;
    /// 解析分片消息目标 Worker 下标；返回 kNatsInvalidWorkerIndex 表示丢弃。
    std::function<size_t(uint32_t, uint64_t)> resolve_worker_index;
    /// 在当前 Worker 的定时器上注册一次性超时任务；返回 timer id（<0 表示不支持）。
    std::function<int64_t(std::chrono::milliseconds, std::function<void()>)> register_timer;
    /// 取消当前 Worker 上的定时器（id < 0 忽略）。
    std::function<void(int64_t)> unregister_timer;
};

/// 注入运行时钩子（进程启动时调用一次；对象由模块持有，无需调用方保活）。
void SetNatsRuntimeHooks(NatsRuntimeHooks hooks);
/// 取当前生效的钩子（未注入时返回默认空实现）。
const NatsRuntimeHooks& GetNatsRuntimeHooks();

/// 分片路由失败的哨兵值（与 Router::kInvalidWorkerIndex 数值一致）。
inline constexpr size_t kNatsInvalidWorkerIndex = static_cast<size_t>(-1);

// ── 错误码 ───────────────────────────────────────────────────────

namespace NatsError {
    constexpr int OK              = 0;
    constexpr int Timeout         = -1;
    constexpr int Disconnected    = -2;
    constexpr int PublishFailed   = -3;
    constexpr int SubscribeFailed = -4;
    constexpr int RequestFailed   = -5;
    constexpr int NoResponders    = -6;   // 服务器回复 "503 No Responders"
}

// ── NatsResult（结果封装）────────────────────────────────────────────────────────
// NatsResult<T>          — 单值：.value 为 T
// NatsResult<T1,T2,...>  — 多个 msgpack 值：.value 为 std::tuple<T1,T2,...>
// NatsResult<void>       — 仅状态，无值

template<typename... Args>
struct NatsResult
{
    int error_code{NatsError::OK};
    using ValueType = std::conditional_t<(sizeof...(Args) == 1),
        std::tuple_element_t<0, std::tuple<Args...>>,
        std::tuple<Args...>>;
    ValueType value{};
};

template<>
struct NatsResult<void>
{
    int error_code{NatsError::OK};
};

// ── 处理器 ──────────────────────────────────────────────────────────
// handler(meta, body_bytes, reply_to)
// 当收到的是 Request 消息时 reply_to 非空。

using NatsHandler = std::function<void(
    const Meta&, const std::vector<uint8_t>&, const std::string&)>;

// ── 单参数路由守卫 ─────────────────────────────────────────────────────
// 变参 Publish/Reply 模板会把额外参数 msgpack 打包进 body。单个
// std::vector<uint8_t> 必须路由到专用的原始字节重载（不能再被 msgpack
// 打包一次），单个 protobuf Message 必须路由到 proto 重载。把它们从
// 变参模板中排除，同时可以防止模板自身的转发调用（总是传
// vector<uint8_t>）再次解析回模板本身——该自递归曾导致无限循环 /
// 运行时栈溢出（MSVC C4717）。

template<typename... Args>
struct IsSingleRawOrProtoArg : std::false_type {};

template<typename T>
struct IsSingleRawOrProtoArg<T> : std::bool_constant<
    std::is_base_of_v<google::protobuf::Message, std::decay_t<T>> ||
    std::is_same_v<std::decay_t<T>, std::vector<uint8_t>>> {};


// ── 分片订阅身份补全器 ──────────────────────────────────────────────
// (meta, body) → player_id。仅在 meta.user_unique_id == 0（老消息没填身份）
// 时调用，用于把身份补齐后再交给 Router 选线程；它不参与选线程决策。
// 新消息应由发送方直接把 player_id 填进 Meta，无需提供本函数。

using NatsShardKeyFn = std::function<uint64_t(const Meta&, const std::vector<uint8_t>&)>;

// ── 订阅上下文（nats.c 回调闭包）───────────────────────────────────────

struct NatsShardSub;

struct NatsSubCtx
{
    uint32_t worker_index{0};
    uint64_t sub_id{0};
    /// 非空表示这是一条进程级分片订阅（按 key 投递到所属逻辑 Worker）
    std::shared_ptr<NatsShardSub> shard_sub;
};

// ── NATS 管理器 ─────────────────────────────────────────────────────

class NatsManager : public Singleton<NatsManager>
{
public:
    NatsManager();
    ~NatsManager();

    NatsManager(const NatsManager&) = delete;
    NatsManager& operator=(const NatsManager&) = delete;

    // ── 连接 ──────────────────────────────────────────────────

    int  Connect(const std::string& url);
    void Disconnect();
    bool IsConnected() const { return connected_.load(std::memory_order_acquire); }

    // ── 发布 ─────────────────────────────────────────────────────

    void Publish(const std::string&       subject,
                 const Meta&              meta,
                 const std::vector<uint8_t>& data = {});

    void Publish(const std::string&       subject,
                 const Meta&              meta,
                 const google::protobuf::Message& msg);

    // 变参 Publish —— 把所有额外参数 msgpack 打包进 body。
    // 单个原始字节（vector<uint8_t>）或 protobuf 参数时禁用
    // （两者都路由到各自的专用非模板重载）。
    template<typename... Args,
        typename = std::enable_if_t<!IsSingleRawOrProtoArg<Args...>::value>>
    void Publish(const std::string& subject,
                 const Meta&        meta,
                 Args&&...          args)
    {
        auto data = gb::msgpack::pack(
            std::make_tuple(std::forward<Args>(args)...));
        Publish(subject, meta, data);
    }

    // ── 订阅 ───────────────────────────────────────────────────
    // handler 通过 thread_local 按订阅 ID 存储。
    // nats.c 回调投递到订阅所在 Worker 的事件队列。
    // 不带队列名 = 广播（每个订阅者各收一份）；
    // QueueSubscribe = 同队列组成员合计只收一份（负载均衡）。

    void Subscribe(const std::string& subject, NatsHandler handler);
    void QueueSubscribe(const std::string& subject, const std::string& queue,
                        NatsHandler handler);

    // ── 进程级分片订阅（多逻辑 Worker 服务的标准用法）──────────────────
    // 主题负责订阅形态，Router 负责选线程，meta.type 负责查回调：
    //   1. 同一 (subject, queue) 只建立一条 NATS 订阅；
    //   2. 消息到达后由 Router::ResolveWorkerIndex(type, player_id) 选目标
    //      Worker（Stateless 取模 / Stateful 实体表 / uid==0 主线程），
    //      判定丢弃时直接丢，不回退主线程；
    //   3. 投递到目标 Worker 线程后，按 meta.type 在该线程槽位的处理器表里
    //      二次分发，与 TCP 的 NetworkManager::FindListenFunction 同构。
    //
    // 每个逻辑 Worker 在 OnStartup() 中登记自己这一片的处理器：
    //   worker_index：当前 Worker 下标（1..N；主线程/单测环境为 0）。
    //   key_of：老消息未填 meta.user_unique_id 时的身份补全器（可为空）。
    //
    // RegisterShardSlot 是「一个主题一个回调」的兼容接口，登记为该槽位的
    // 默认处理器；RegisterShardTypeHandler 是「一个主题多个消息编号」的新接口。
    // 两者可混用，精确编号优先于默认处理器。
    // ServerApp::OnStartup() 末尾调用 ActivateSharded() 统一激活；
    // 无 Normal Worker 的单测环境会在登记时自动激活。
    void RegisterShardSlot(const std::string& subject,
                           const std::string& queue,
                           size_t             worker_index,
                           NatsShardKeyFn     key_of,
                           NatsHandler        handler);

    /// 为分片订阅登记「消息编号 → 回调」（同一主题可登记多个编号）。
    /// 消息仍由 Router 按 player_id 选线程，本接口只决定目标线程里执行哪个函数。
    /// 入站 Msg / Request 均走此表；Response 由 inbox 链路处理，不进此表。
    /// key_of：meta.user_unique_id 为 0 时从 body 补齐分片身份（可按 meta.type 分派）；
    ///         不传则要求发送方把 player_id 填进 meta.user_unique_id，否则落主线程。
    void RegisterShardTypeHandler(const std::string& subject,
                                  const std::string& queue,
                                  size_t             worker_index,
                                  uint32_t           message_type,
                                  NatsHandler        handler,
                                  NatsShardKeyFn     key_of = {});

    /// 为所有已登记的分片订阅建立 NATS 订阅（幂等；已激活的跳过）。
    void ActivateSharded();

    // 通用 Subscribe 模板 —— 变参，支持多值 msgpack：
    //   Subscribe<MyProto>("sub", [](NatsResult<MyProto> r) { ... });        // protobuf
    //   Subscribe<int>("sub", [](NatsResult<int> r) { ... });                // 单值 msgpack
    //   Subscribe<int,float>("sub", [](NatsResult<int,float> r) {            // 多值 msgpack
    //       auto [a, b] = r.value;
    //   });
    template<typename... Args>
    void Subscribe(const std::string& subject,
                   std::function<void(NatsResult<Args...>)> handler)
    {
        Subscribe(subject, WrapTypedHandler<Args...>(std::move(handler)));
    }

    // 带队列组的类型化订阅（与 Subscribe 相同的解码规则，只是多传队列名）。
    template<typename... Args>
    void QueueSubscribe(const std::string& subject, const std::string& queue,
                        std::function<void(NatsResult<Args...>)> handler)
    {
        QueueSubscribe(subject, queue, WrapTypedHandler<Args...>(std::move(handler)));
    }

    // ── 请求（仅协程）───────────────────────────────────────────────────

    using RequestCallback = std::function<void(int, std::vector<uint8_t>)>;

    void AsyncRequest(const std::string&          subject,
                      const Meta&                 meta,
                      const std::vector<uint8_t>& data,
                      RequestCallback             callback,
                      std::chrono::milliseconds   timeout = std::chrono::seconds(5));

    async_simple::coro::Lazy<NatsResult<std::vector<uint8_t>>> RequestRaw(
        const std::string&          subject,
        const Meta&                 meta,
        const std::vector<uint8_t>& data,
        std::chrono::milliseconds   timeout = std::chrono::seconds(5));

    template<typename T>
    async_simple::coro::Lazy<NatsResult<T>> Request(
        const std::string&          subject,
        const Meta&                 meta,
        const std::vector<uint8_t>& data,
        std::chrono::milliseconds   timeout = std::chrono::seconds(5))
    {
        auto raw = co_await RequestRaw(subject, meta, data, timeout);
        if (raw.error_code != NatsError::OK)
        {
            if constexpr (std::is_void_v<T>)
                co_return NatsResult<T>{raw.error_code};
            else
                co_return NatsResult<T>{raw.error_code};
        }
        if constexpr (std::is_void_v<T>)
        {
            co_return NatsResult<T>{NatsError::OK};
        }
        else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
        {
            co_return NatsResult<T>{NatsError::OK, std::move(raw.value)};
        }
        else
        {
            auto tuple = gb::msgpack::unpack<T>(raw.value);
            co_return NatsResult<T>{NatsError::OK, std::get<0>(std::move(tuple))};
        }
    }

    // ── protobuf 请求 / 响应 ────────────────────────────────────
    //   auto result = co_await NatsManager::Instance()->Request<MyProto>(
    //       "sub", meta, request_msg);
    //   result.value 为 MyProto 值。

    template<typename ProtoMsg>
    async_simple::coro::Lazy<NatsResult<ProtoMsg>> Request(
        const std::string&          subject,
        const Meta&                 meta,
        const google::protobuf::Message& request,
        std::chrono::milliseconds   timeout = std::chrono::seconds(5))
    {
        std::string proto_data;
        if (!detail::ProtoSerializeToString(request, proto_data))
        {
            co_return NatsResult<ProtoMsg>{NatsError::RequestFailed};
        }
        std::vector<uint8_t> data(proto_data.begin(), proto_data.end());

        auto raw = co_await RequestRaw(subject, meta, data, timeout);
        if (raw.error_code != NatsError::OK)
        {
            co_return NatsResult<ProtoMsg>{raw.error_code};
        }

        ProtoMsg response;
        if (!response.ParseFromArray(raw.value.data(),
                                     static_cast<int>(raw.value.size())))
        {
            co_return NatsResult<ProtoMsg>{NatsError::RequestFailed};
        }

        co_return NatsResult<ProtoMsg>{NatsError::OK, std::move(response)};
    }

    // 变参 Request —— msgpack 打包请求参数，msgpack 解包响应。
    //   auto r = co_await Request<int,float>("sub", meta, arg1, arg2);
    //   当 Ret 打包数量 > 1 时 r.value 为 tuple<int,float>，否则直接为 T。
    // SFINAE：当 Args 恰好是单个 vector<uint8_t> 或单个 protobuf
    // 消息时禁用（委托给已有的 raw / proto 重载）。
    template<typename... Ret, typename... Args,
        typename = std::enable_if_t<
            (sizeof...(Args) > 1) ||
            (sizeof...(Args) == 1 && !std::is_same_v<
                std::decay_t<std::tuple_element_t<0, std::tuple<Args...>>>,
                std::vector<uint8_t>> &&
                !std::is_base_of_v<google::protobuf::Message,
                    std::decay_t<std::tuple_element_t<0, std::tuple<Args...>>>>)>>
    async_simple::coro::Lazy<NatsResult<Ret...>> Request(
        const std::string& subject,
        const Meta&        meta,
        Args&&...          args)
    {
        auto data = gb::msgpack::pack(
            std::make_tuple(std::forward<Args>(args)...));
        auto raw = co_await RequestRaw(subject, meta, data);
        if (raw.error_code != NatsError::OK)
            co_return NatsResult<Ret...>{raw.error_code};

        if constexpr (sizeof...(Ret) == 0)
        {
            co_return NatsResult<Ret...>{NatsError::OK};
        }
        else if constexpr (sizeof...(Ret) == 1)
        {
            using T = std::tuple_element_t<0, std::tuple<Ret...>>;
            auto tuple = gb::msgpack::unpack<T>(raw.value);
            co_return NatsResult<Ret...>{NatsError::OK, std::get<0>(std::move(tuple))};
        }
        else
        {
            using TupleType = std::tuple<Ret...>;
            auto tuple = gb::msgpack::unpack<TupleType>(raw.value);
            co_return NatsResult<Ret...>{NatsError::OK, std::get<0>(std::move(tuple))};
        }
    }

    // ── 回复 ───────────────────────────────────────────────────────

    void Reply(const std::string&       reply_to,
               const Meta&              meta,
               const std::vector<uint8_t>& data = {});

    void Reply(const std::string&       reply_to,
               const Meta&              meta,
               const google::protobuf::Message& msg);

    // 变参 Reply —— 把所有额外参数 msgpack 打包进 body。
    // 单个原始字节（vector<uint8_t>）或 protobuf 参数时禁用
    // （两者都路由到各自的专用非模板重载）。
    template<typename... Args,
        typename = std::enable_if_t<!IsSingleRawOrProtoArg<Args...>::value>>
    void Reply(const std::string& reply_to,
               const Meta&        meta,
               Args&&...          args)
    {
        auto data = gb::msgpack::pack(
            std::make_tuple(std::forward<Args>(args)...));
        Reply(reply_to, meta, data);
    }

private:
    // 连接状态回调（cnats 自动重连由库内线程驱动）
    static void OnNatsDisconnected(natsConnection* nc, void* closure);
    static void OnNatsReconnected(natsConnection* nc, void* closure);
    static void OnNatsClosed(natsConnection* nc, void* closure);

private:
    /// 队列名/主题统一订阅入口；queue 为空时走普通订阅（广播）。
    void SubscribeInternal(const std::string& subject, const std::string& queue,
                           NatsHandler handler);

    /// 把类型化回调包装成原始 NatsHandler（protobuf / msgpack / 多值）。
    template<typename... Args>
    static NatsHandler WrapTypedHandler(
        std::function<void(NatsResult<Args...>)> handler)
    {
        return [handler = std::move(handler)](
            const Meta& /*meta*/, const std::vector<uint8_t>& body, const std::string& /*reply_to*/)
        {
            if constexpr (sizeof...(Args) == 1)
            {
                using T = std::tuple_element_t<0, std::tuple<Args...>>;
                if constexpr (std::is_base_of_v<google::protobuf::Message, T>)
                {
                    T msg;
                    if (!msg.ParseFromArray(body.data(), static_cast<int>(body.size())))
                    {
                        handler(NatsResult<Args...>{NatsError::RequestFailed});
                        return;
                    }
                    handler(NatsResult<Args...>{NatsError::OK, std::move(msg)});
                }
                else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
                {
                    handler(NatsResult<Args...>{NatsError::OK, body});
                }
                else
                {
                    auto tuple = gb::msgpack::unpack<T>(body);
                    handler(NatsResult<Args...>{NatsError::OK, std::get<0>(std::move(tuple))});
                }
            }
            else
            {
                // 多值：msgpack 解包进 tuple
                using TupleType = std::tuple<Args...>;
                auto tuple = gb::msgpack::unpack<TupleType>(body);
                handler(NatsResult<Args...>{NatsError::OK, std::get<0>(std::move(tuple))});
            }
        };
    }

    // nats.c 回调（静态 —— 在 nats.c 的 IO 线程上触发）
    static void OnNatsSubMsg(natsConnection* nc, natsSubscription* sub,
                             natsMsg* msg, void* closure);
    static void OnNatsInboxMsg(natsConnection* nc, natsSubscription* sub,
                               natsMsg* msg, void* closure);

    // 内部辅助
    std::string     GenInbox();
    static bool     IsNatsInbox(const std::string& subject);
    static uint32_t ParseInboxWorkerIndex(const std::string& inbox);

private:
    natsConnection*   conn_{nullptr};
    natsOptions*      opts_{nullptr};
    std::atomic<bool> connected_{false};

    // NatsSubCtx 跟踪（用于 Disconnect 时清理）
    std::mutex                                sub_ctx_mutex_;
    std::vector<std::unique_ptr<NatsSubCtx>>  sub_ctxs_;
    /// 每次订阅分配唯一 ID，回调按 ID 取 handler（支持同 subject 多订阅/通配符重叠）
    std::atomic<uint64_t>                     next_sub_id_{1};

    // 进程级分片订阅表：key = queue + '\x1f' + subject
    std::mutex                                              sharded_mutex_;
    std::unordered_map<std::string, std::shared_ptr<NatsShardSub>> sharded_subs_;
};

}

// ============================================================================
// common/middleware/nats/nats_shard_dispatch.h — NATS 分片订阅的分发骨架
//
// 三层职责严格分开，TCP 与 NATS 共用后两层：
//   1. 主题（NATS）：负责「从哪来、走队列组还是广播、发给哪个实例」；
//   2. 选线程：唯一决策者是 Router::ResolveWorkerIndex(type, uid)，
//      天然支持 Stateless 取模 / Stateful 实体表 / 系统消息主线程 / 未绑定丢弃；
//   3. 查回调：进入目标 Worker 线程后，按 meta.type 在该线程槽位的
//      「编号 → 回调」表里二次分发，与 NetworkManager::FindListenFunction 同构。
//
// 因此「一个主题承载多种消息」不需要新增主题或订阅：
//   主题只挂一个框架统一生成的分发入口（每 Worker 槽位一个），
//   入口内部读显式的 type 表；加一种消息只是往表里登记一行。
//
// 请求/回复边界：入站 Msg / Request 走上面三层；Response 属于请求-回复链路，
// 由一次性 inbox（OnNatsInboxMsg）直接唤醒发起方，不进 type 表。
// ============================================================================


namespace gb {/// 单个分片订阅（主题）的处理器表：Worker 槽位 × 消息编号 → 回调。
/// 槽位 0 是主线程槽位，同时也是所有 Worker 的全局兜底表。
/// 对外只暴露「每槽位一个入口函数」，符合 NatsShardSub::slots[wi] 的形状。
class NatsShardHandlerTable
{
public:
    using HandlerPtr = std::shared_ptr<NatsHandler>;

    /// 登记某槽位的某编号处理器（一个主题多个消息编号用这个）。
    /// 同槽位同编号重复登记时后者覆盖前者。
    void RegisterType(size_t worker_index, uint32_t message_type, NatsHandler handler);

    /// 登记某槽位的默认处理器（兼容老接口 RegisterShardSlot：一个主题一个回调）。
    void RegisterDefault(size_t worker_index, NatsHandler handler);

    /// 取该槽位的分发入口；该槽位无任何登记时返回空。
    HandlerPtr Entry(size_t worker_index) const;

    /// 已登记入口的槽位数（ActivateSharded 日志用）。
    size_t EntryCount() const;

    /// 某槽位登记的编号数（诊断 / 单测）。
    size_t TypeCount(size_t worker_index) const;

    void Clear();

    /// 按 (槽位, meta.type) 二次分发。返回是否找到并调用了回调。
    /// 仅供分发入口与单测调用；执行回调时不持表锁。
    /// MsgMode::Response 一律不进表（回复走 inbox）。
    bool Dispatch(size_t worker_index, const Meta& meta,
                  const std::vector<uint8_t>& body, const std::string& reply_to) const;

private:
    struct Slot
    {
        std::unordered_map<uint32_t, HandlerPtr> by_type;
        HandlerPtr default_handler;
        HandlerPtr entry;
    };

    mutable std::mutex                      mutex_;
    std::array<Slot, NatsMaxWorkerSlots>    slots_{};
};

/// 分片目标 Worker 解析器的注入签名（由 assembly 适配 Router::ResolveWorkerIndex）。
using NatsWorkerIndexResolver = std::function<size_t(uint32_t, uint64_t)>;

/// 分片订阅消息的目标 Worker 解析：
///   normal_worker_count == 0（单测 / 无 Normal Worker 进程）→ 固定主线程槽位 0；
///   其余情况调用注入的 resolver（Router::ResolveWorkerIndex），
///   kNatsInvalidWorkerIndex 表示路由判定丢弃（如 Stateful 未绑定实体）。
size_t ResolveShardWorkerIndex(const NatsWorkerIndexResolver& resolver,
                               uint32_t message_type,
                               uint64_t user_unique_id, size_t normal_worker_count);

/// 老消息身份补全：Meta 里已带 player_id 时原样返回；为 0 且登记了 key_of 时
/// 从 body 提取。key_of 抛异常 / 返回 0 时返回 0（由 Router 按系统消息落主线程）。
/// 只补身份，不参与选线程决策。
uint64_t CompleteShardPlayerId(const Meta& meta, const std::vector<uint8_t>& body,
                               const NatsShardKeyFn& key_of);

}

// NatsManager 内部实现共享定义（仅 nats_manager*.cpp 使用，不对外暴露）。

namespace gb {// ── 载荷辅助 ──────────────────────────────────────────────────

namespace detail
{

inline std::vector<uint8_t> BuildPayload(const Meta& meta,
                                          const std::vector<uint8_t>& body)
{
    // NATS 载荷固定只拼旧版 30 字节 Meta：trace 走消息头 X-Trace-Id，
    // 这样 Go 侧 protocol.Wrap/Unwrap 无需改动，线协议保持兼容。
    std::vector<uint8_t> payload(kMetaWireSize);
    std::memcpy(payload.data(), &meta, kMetaWireSize);
    if (!body.empty())
        payload.insert(payload.end(), body.begin(), body.end());
    return payload;
}

/// 统一发布入口：当前线程存在 trace 上下文时，把 X-Trace-Id 写入 NATS 消息头
/// （不改动 30 字节 Meta 线协议，Go 服务/C++ 订阅端均可透明兼容）。
inline natsStatus PublishMessage(natsConnection*            conn,
                                 const std::string&         subject,
                                 const std::string&         reply_to,
                                 const std::vector<uint8_t>& payload)
{
    natsStatus s = NATS_OK;
    const std::string& tid = gb::trace::Current();
    if (tid.empty())
    {
        if (reply_to.empty())
            s = natsConnection_Publish(conn, subject.c_str(),
                payload.data(), static_cast<int>(payload.size()));
        else
            s = natsConnection_PublishRequest(conn, subject.c_str(), reply_to.c_str(),
                payload.data(), static_cast<int>(payload.size()));
    }
    else
    {
        natsMsg* msg = nullptr;
        s = natsMsg_Create(&msg, subject.c_str(),
            reply_to.empty() ? nullptr : reply_to.c_str(),
            payload.empty() ? nullptr : reinterpret_cast<const char*>(payload.data()),
            static_cast<int>(payload.size()));
        if (s == NATS_OK)
        {
            s = natsMsgHeader_Set(msg, gb::trace::kHeaderName, tid.c_str());
            if (s == NATS_OK)
                s = natsConnection_PublishMsg(conn, msg);
            natsMsg_Destroy(msg);
        }
    }

    auto& nats_metrics = gb::metrics::Metrics::Instance().Nats();
    if (s == NATS_OK)
        nats_metrics.OnPublished();
    else
        nats_metrics.OnDropped();
    return s;
}

/// 在销毁 natsMsg 之前取出 X-Trace-Id 头；非法/缺失返回空串。
inline std::string ExtractTraceId(natsMsg* msg)
{
    const char* value = nullptr;
    if (natsMsgHeader_Get(msg, gb::trace::kHeaderName, &value) != NATS_OK || value == nullptr)
        return {};
    if (!gb::trace::IsValid(value))
        return {};
    return gb::trace::NormalizeOrGenerate(value);
}

} // namespace detail

// ── thread_local 每 Worker 上下文 ──────────────────────────────────

struct TLS_Nats
{
    // 持久订阅：订阅 ID → handler（每条 NATS 订阅独立，支持同 subject 多订阅）
    std::unordered_map<uint64_t, NatsHandler> subs;

    // 挂起的请求-响应：inbox → promise + 定时器上下文
    struct PendingRequest
    {
        std::shared_ptr<async_simple::Promise<
            NatsResult<std::vector<uint8_t>>>> promise;
        std::shared_ptr<NatsManager::RequestCallback> callback;
        natsSubscription* nats_sub{nullptr};
        int64_t           timer_id{-1};
    };
    std::unordered_map<std::string, PendingRequest> pending;

    // Inbox 计数器（每 Worker，无需原子操作 —— 单线程访问）
    uint64_t inbox_seq{0};
};

// 定义位于实现单元 nats_manager.cpp（避免模块接口内 thread_local 非平凡析构
// 触发 MSVC 以 C++ 修饰名引用 CRT 的 C 符号 __tlregdtor 导致 LNK2019）。
TLS_Nats& tlsNats();

struct NatsShardSub
{
    std::string    subject;
    std::string    queue;
    /// 老消息没在 Meta 里填 player_id 时的身份补全器（不参与选线程）。
    NatsShardKeyFn key_of;
    std::mutex     mutex;
    /// 槽位下标 = Worker 下标：0 = 主线程，1..N = Normal Worker。
    /// 每个槽位存一个框架统一生成的「分发入口」，入口内部按 meta.type
    /// 读显式的编号表二次分发（见 nats_shard_dispatch.h）。
    NatsShardHandlerTable handlers;
    std::atomic<bool>     active{false};
};

inline std::string ShardSubMapKey(const std::string& queue,
                                   const std::string& subject)
{
    return queue + '\x1f' + subject;
}

namespace detail
{
/// ── 运行时钩子调用辅助（未注入时按无 Worker 单测语义）────────────────

inline size_t CurrentWorkerIndex()
{
    const auto& h = GetNatsRuntimeHooks();
    return h.current_worker_index ? h.current_worker_index() : 0;
}

inline size_t NormalWorkerCount()
{
    const auto& h = GetNatsRuntimeHooks();
    return h.normal_worker_count ? h.normal_worker_count() : 0;
}

inline bool PostToWorker(size_t worker_index, std::function<void()> fn)
{
    const auto& h = GetNatsRuntimeHooks();
    if (h.post_to_worker)
        return h.post_to_worker(worker_index, std::move(fn));
    if (!fn)
        return false;
    fn();
    return true;
}

inline size_t ResolveShardWorker(uint32_t message_type, uint64_t user_unique_id)
{
    const auto& h = GetNatsRuntimeHooks();
    return ResolveShardWorkerIndex(h.resolve_worker_index, message_type,
                                   user_unique_id, NormalWorkerCount());
}

inline int64_t RegisterTimer(std::chrono::milliseconds timeout, std::function<void()> fn)
{
    const auto& h = GetNatsRuntimeHooks();
    if (!h.register_timer)
        return -1;
    return h.register_timer(timeout, std::move(fn));
}

inline void UnregisterTimer(int64_t timer_id)
{
    if (timer_id < 0)
        return;
    const auto& h = GetNatsRuntimeHooks();
    if (h.unregister_timer)
        h.unregister_timer(timer_id);
}

} // namespace detail

}
} // export
