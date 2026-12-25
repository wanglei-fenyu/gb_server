#pragma once
#include "misc/singleton.h"
#include "msgpack/msgpack.hpp"
#include "network/io/message_meta.h"
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <google/protobuf/message.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <tuple>
#include <type_traits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct __natsConnection;
struct __natsOptions;
struct __natsSubscription;
struct __natsMsg;
typedef struct __natsConnection natsConnection;
typedef struct __natsOptions natsOptions;
typedef struct __natsSubscription natsSubscription;
typedef struct __natsMsg natsMsg;

NAMESPACE_BEGIN(gb)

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


// ── 订阅上下文（nats.c 回调闭包）───────────────────────────────────────

struct NatsSubCtx
{
    uint32_t    worker_index{0};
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
    // handler 通过 thread_local 按 Worker 分别存储。
    // nats.c 回调投递到订阅所在 Worker 的事件队列。

    void Subscribe(const std::string& subject, NatsHandler handler);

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
        Subscribe(subject, [handler = std::move(handler)](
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
        });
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
        if (!request.SerializeToString(&proto_data))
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
};

NAMESPACE_END
