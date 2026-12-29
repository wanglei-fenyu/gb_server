module;

#include <source_location>
#include <string>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <nats/nats.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <array>
#include <unordered_map>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <tuple>
#include <type_traits>
#include <vector>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>
module gb.middleware.nats;
import gb.base.config;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
// 持久订阅：普通订阅、队列组订阅与统一入口。

namespace gb {// ── 订阅 ────────────────────────────────────────────────────────
//
// 每条 NATS 订阅分配一个唯一 sub_id，并把 handler 存入当前 Worker
// 的 thread_local 映射。nats.c 回调（OnNatsSubMsg）把消息回投到该
// Worker，并按 sub_id 精确取 handler —— 处理器运行在订阅所在线程，
// 热路径无需加锁；同一 Worker 对同一 subject 多次订阅、队列订阅与
// 广播旁路共存、通配符订阅重叠时，每条订阅各触发自己的 handler，
// 与 NATS 原生语义一致。

void NatsManager::Subscribe(const std::string& subject, NatsHandler handler)
{
    SubscribeInternal(subject, {}, std::move(handler));
}

void NatsManager::QueueSubscribe(const std::string& subject, const std::string& queue,
                                 NatsHandler handler)
{
    if (queue.empty())
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] QueueSubscribe '{}' failed: queue name is empty", subject);
        return;
    }
    SubscribeInternal(subject, queue, std::move(handler));
}

void NatsManager::SubscribeInternal(const std::string& subject, const std::string& queue,
                                    NatsHandler handler)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] Subscribe before Connect");
        return;
    }

    // 为每条订阅分配唯一 ID，并捕获当前 Worker 索引
    const uint32_t wi = static_cast<uint32_t>(detail::CurrentWorkerIndex());

    const uint64_t sub_id = next_sub_id_.fetch_add(1, std::memory_order_relaxed);

    // 把处理器存入该 Worker 的 thread_local 存储（无锁，按订阅 ID 索引）
    tlsNats().subs[sub_id] = std::move(handler);

    // 分配 nats.c 会回传给 OnNatsSubMsg 的
    // 每订阅上下文。在连接关闭后的 Disconnect() 中释放。
    auto ctx = std::make_unique<NatsSubCtx>();
    ctx->worker_index = wi;
    ctx->sub_id       = sub_id;

    // 逻辑 subject / queue → wire 形态：<cluster>.<subject>、<cluster>-<queue>
    const std::string wire_subject = gb::config::ClusterSubject(subject);
    const std::string wire_queue   = gb::config::ClusterQueue(queue);

    natsSubscription* nats_sub = nullptr;
    natsStatus s = NATS_OK;
    if (wire_queue.empty())
    {
        s = natsConnection_Subscribe(
            &nats_sub, conn_, wire_subject.c_str(),
            &NatsManager::OnNatsSubMsg, ctx.get());
    }
    else
    {
        s = natsConnection_QueueSubscribe(
            &nats_sub, conn_, wire_subject.c_str(), wire_queue.c_str(),
            &NatsManager::OnNatsSubMsg, ctx.get());
    }

    if (s != NATS_OK)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] {} '{}'{} failed: {}",
                  wire_queue.empty() ? "Subscribe" : "QueueSubscribe", wire_subject,
                  wire_queue.empty() ? "" : " (queue=" + wire_queue + ")",
                  natsStatus_GetText(s));
        tlsNats().subs.erase(sub_id);
        return;
    }

    // 跟踪上下文，便于 Disconnect 释放
    {
        std::lock_guard<std::mutex> lock(sub_ctx_mutex_);
        sub_ctxs_.push_back(std::move(ctx));
    }

    if (wire_queue.empty())
        gb::log::Info(std::source_location::current(), "[NatsManager] subscribed to '{}' (worker {})", wire_subject, wi);
    else
        gb::log::Info(std::source_location::current(), "[NatsManager] queue-subscribed to '{}' queue='{}' (worker {})",
                 wire_subject, wire_queue, wi);
}

}
