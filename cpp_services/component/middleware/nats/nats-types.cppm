// ============================================================================
// gb.middleware.nats : types — NATS 错误码/结果/处理器类型与订阅上下文
// ============================================================================
module;
#include <asio.hpp>
#include <memory>
#include <chrono>
#include <functional>
#include <tuple>
#include <type_traits>
#include <string>
#include <vector>
#include <cstdint>

export module gb.middleware.nats : types;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
import gb.base.proto_fwd;
export {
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
}
} // export
