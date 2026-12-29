module;

#include <source_location>
#include <string>
#include <vector>
#include <utility>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <nats/nats.h>
#include <asio.hpp>
#include <asio/error.hpp>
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
#include <async_simple/coro/FutureAwaiter.h>
module gb.middleware.nats;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
// nats.c 回调：订阅消息与 inbox 响应（在 nats.c IO 线程触发）。

namespace gb {// ══════════════════════════════════════════════════════════════════════
// nats.c 回调（在 nats.c 内部 IO 线程上触发）
// ══════════════════════════════════════════════════════════════════════

// ── OnNatsSubMsg（订阅消息回调）─────────────────────────────────────────────────────
// 供 Subscribe() / QueueSubscribe() 创建的持久订阅使用。
// 闭包是持有订阅 Worker 索引与订阅 ID 的 NatsSubCtx*。
// 通配符匹配由 NATS 服务端完成，回调天然属于触发它的那条订阅，
// 因此按 sub_id 取 handler 即可，无需再做 subject 反查。

void NatsManager::OnNatsSubMsg(natsConnection*  /*nc*/,
                               natsSubscription* /*sub*/,
                               natsMsg*         msg,
                               void*            closure)
{
    if (!msg)
        return;
    auto* ctx = static_cast<NatsSubCtx*>(closure);
    if (!ctx)
    {
        natsMsg_Destroy(msg);
        return;
    }
    const uint32_t worker_index = ctx->worker_index;
    const uint64_t sub_id       = ctx->sub_id;

    // 在销毁 natsMsg 前取出全部数据
    const char* subject_cstr = natsMsg_GetSubject(msg);
    if (!subject_cstr)
    {
        natsMsg_Destroy(msg);
        return;
    }
    std::string subject = subject_cstr;

    const char* data_cstr = natsMsg_GetData(msg);
    int         data_len  = natsMsg_GetDataLength(msg);
    std::vector<uint8_t> payload;
    if (data_cstr && data_len > 0)
        payload.assign(
            reinterpret_cast<const uint8_t*>(data_cstr),
            reinterpret_cast<const uint8_t*>(data_cstr) + data_len);

    const char* reply_cstr = natsMsg_GetReply(msg);
    std::string reply_to = reply_cstr ? reply_cstr : "";
    std::string trace_id = detail::ExtractTraceId(msg);

    natsMsg_Destroy(msg);

    // ── 进程级分片订阅：Router 选线程 → 目标线程按 meta.type 二次分发 ──
    if (ctx->shard_sub)
    {
        auto                 sub = ctx->shard_sub;
        Meta                 meta{};
        std::vector<uint8_t> body;
        if (payload.size() < kMetaWireSize)
        {
            gb::metrics::Metrics::Instance().Nats().OnDropped("invalid_meta");
            gb::log::Warn(std::source_location::current(), "[NatsManager] sharded message '{}' has invalid meta ({} bytes)",
                     subject, payload.size());
            return;
        }
        std::memcpy(&meta, payload.data(), kMetaWireSize);
        body.assign(payload.begin() + kMetaWireSize, payload.end());

        // 老消息没在 Meta 里带 player_id 时按主题登记的身份补全器补齐；
        // 补齐后仍由 Router 统一决策，NatsManager 不再自己算分片。
        const uint64_t player_id = CompleteShardPlayerId(meta, body, sub->key_of);

        const size_t target = detail::ResolveShardWorker(meta.type, player_id);
        if (target == kNatsInvalidWorkerIndex)
        {
            // Stateful 未绑定实体等：Router 判定丢弃，绝不回退主线程，
            // 否则又会出现「先投错线程、再查实体表转发」的补丁逻辑。
            gb::metrics::Metrics::Instance().Nats().OnDropped("no_worker");
            gb::log::Debug(std::source_location::current(), "[NatsManager] sharded message '{}' type {} player {} has no worker",
                      subject, meta.type, player_id);
            return;
        }

        // 槽位仍是「一个函数」：框架统一生成的分发入口，内部按 meta.type 查编号表。
        // 目标槽位未登记时按槽位 0 的全局表兜底，但投递线程不变（与 TCP 同构）。
        auto handler = sub->handlers.Entry(target);
        if (!handler)
            handler = sub->handlers.Entry(0);
        if (!handler)
        {
            gb::log::Debug(std::source_location::current(), "[NatsManager] no sharded handler for '{}' target worker {}", subject, target);
            return;
        }
        detail::PostToWorker(
            target, [handler, meta, body = std::move(body), reply_to, trace_id]() {
                gb::trace::ScopedTrace trace_scope(trace_id);
                (*handler)(meta, body, reply_to);
            });
        return;
    }

    // 路由到订阅所在的 Worker 线程
    detail::PostToWorker(
        static_cast<size_t>(worker_index),
        [sub_id, subject, reply_to, payload, trace_id]() {
            // 还原发布方 trace 上下文，处理器及其嵌套发布/日志自动继承
            gb::trace::ScopedTrace trace_scope(trace_id);
            auto& tls = tlsNats();
            auto it = tls.subs.find(sub_id);
            if (it == tls.subs.end())
            {
                gb::log::Debug(std::source_location::current(), "[NatsManager] no handler for subscription {} (subject '{}')",
                          sub_id, subject);
                return;
            }
            Meta meta{};
            std::vector<uint8_t> body;
            if (payload.size() >= kMetaWireSize)
            {
                std::memcpy(&meta, payload.data(), kMetaWireSize);
                body.assign(payload.begin() + kMetaWireSize, payload.end());
            }
            it->second(meta, body, reply_to);
        });
}

// ── OnNatsInboxMsg（收件箱消息回调）───────────────────────────────────────────────────
// 供 RequestRaw 创建的 inbox 订阅使用。
// worker_index 从 inbox 名本身解析，因此
// 闭包参数未使用。

void NatsManager::OnNatsInboxMsg(natsConnection*  /*nc*/,
                                 natsSubscription* /*sub*/,
                                 natsMsg*         msg,
                                 void*            /*closure*/)
{
    // 取出 inbox（主题本身就是 inbox 名）
    const char* subject_cstr = natsMsg_GetSubject(msg);
    if (!subject_cstr)
    {
        natsMsg_Destroy(msg);
        return;
    }
    std::string inbox = subject_cstr;

    // 从 inbox 名解析发起请求的 Worker
    uint32_t worker_index = ParseInboxWorkerIndex(inbox);

    // 检测服务端 "503 No Responders" 状态消息：当
    // PublishRequest 的目标主题没有订阅者时，现代 NATS
    // 服务器会立即向 inbox 回复一条带
    // "Status: 503" 头的空消息，而不是让请求超时。
    // 应将其视为错误，而非成功回复。
    const bool no_responders = natsMsg_IsNoResponders(msg) != 0;

    // 在销毁 msg 前取出载荷与 trace 头
    const char* data_cstr = natsMsg_GetData(msg);
    int         data_len  = natsMsg_GetDataLength(msg);
    std::vector<uint8_t> payload;
    if (data_cstr && data_len > 0)
        payload.assign(
            reinterpret_cast<const uint8_t*>(data_cstr),
            reinterpret_cast<const uint8_t*>(data_cstr) + data_len);
    std::string trace_id = detail::ExtractTraceId(msg);

    natsMsg_Destroy(msg);

    // 路由回发起请求的 Worker 线程
    detail::PostToWorker(
        static_cast<size_t>(worker_index),
        [inbox, payload, no_responders, trace_id]() {
            gb::trace::ScopedTrace trace_scope(trace_id);
            auto& tls = tlsNats();
            auto it = tls.pending.find(inbox);
            if (it == tls.pending.end())
                return;  // 请求已超时

            // 取消超时定时器
            if (it->second.timer_id >= 0)
                detail::UnregisterTimer(it->second.timer_id);

            // 销毁订阅（nats.c 已自动取消订阅，
            // 这里仅释放 natsSubscription 资源）
            if (it->second.nats_sub)
            {
                natsSubscription_Destroy(it->second.nats_sub);
                it->second.nats_sub = nullptr;
            }

            // 解析 Meta + 消息体
            Meta meta{};
            std::vector<uint8_t> body;
            if (payload.size() >= kMetaWireSize)
            {
                std::memcpy(&meta, payload.data(), kMetaWireSize);
                body.assign(payload.begin() + kMetaWireSize, payload.end());
            }

            // 完成 promise
            const int error_code =
                no_responders ? NatsError::NoResponders : NatsError::OK;
            auto promise = std::move(it->second.promise);
            auto callback = std::move(it->second.callback);
            tls.pending.erase(it);
            if (promise)
            {
                promise->setValue(
                    NatsResult<std::vector<uint8_t>>{
                        error_code, body});
            }
            if (callback && *callback)
            {
                (*callback)(error_code, std::move(body));
            }
        });
}

}
