// NatsManager 内部实现共享定义（仅 nats_manager*.cpp 使用，不对外暴露）。
#pragma once
#include "middleware/nats/nats_manager.h"
#include "middleware/nats/nats_shard_dispatch.h"
#include "log/log.h"
#include "network/manager/network_manager.h"
#include "observability/metrics_facade.h"
#include "observability/trace.h"
#include "worker/worker_manager.h"
#include "worker/worker.h"
#include "timer/timer_manager.h"
#include <nats/nats.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>
#include <memory>
#include <string>

NAMESPACE_BEGIN(gb)

// ── 载荷辅助 ──────────────────────────────────────────────────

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

inline TLS_Nats& tlsNats()
{
    static thread_local TLS_Nats tls;
    return tls;
}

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

NAMESPACE_END
