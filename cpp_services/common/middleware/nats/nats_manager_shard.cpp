module;

#include <source_location>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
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
// 进程级分片订阅：槽位登记、编号登记与统一激活。

namespace gb {// ── 进程级分片订阅 ───────────────────────────────────────────────

void NatsManager::RegisterShardSlot(const std::string& subject,
                                    const std::string& queue,
                                    size_t             worker_index,
                                    NatsShardKeyFn     key_of,
                                    NatsHandler        handler)
{
    if (worker_index >= NatsMaxWorkerSlots)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] RegisterShardSlot '{}' worker_index {} out of range (max {})",
                  subject, worker_index, NatsMaxWorkerSlots - 1);
        return;
    }
    if (!handler)
        return;

    {
        std::lock_guard<std::mutex> lock(sharded_mutex_);
        auto& entry = sharded_subs_[ShardSubMapKey(queue, subject)];
        if (!entry)
        {
            entry            = std::make_shared<NatsShardSub>();
            entry->subject   = subject;
            entry->queue     = queue;
        }
        std::lock_guard<std::mutex> slot_lock(entry->mutex);
        if (key_of && !entry->key_of)
            entry->key_of = std::move(key_of);
        entry->handlers.RegisterDefault(worker_index, std::move(handler));
    }

    // 单测/无 Normal Worker 环境：无需等待 App::OnStartup 批量激活，登记即建立订阅。
    if (detail::NormalWorkerCount() == 0)
        ActivateSharded();
}

void NatsManager::RegisterShardTypeHandler(const std::string& subject,
                                           const std::string& queue,
                                           size_t             worker_index,
                                           uint32_t           message_type,
                                           NatsHandler        handler,
                                           NatsShardKeyFn     key_of)
{
    if (worker_index >= NatsMaxWorkerSlots)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] RegisterShardTypeHandler '{}' worker_index {} out of range (max {})",
                  subject, worker_index, NatsMaxWorkerSlots - 1);
        return;
    }
    if (!handler)
        return;

    {
        std::lock_guard<std::mutex> lock(sharded_mutex_);
        auto& entry = sharded_subs_[ShardSubMapKey(queue, subject)];
        if (!entry)
        {
            entry          = std::make_shared<NatsShardSub>();
            entry->subject = subject;
            entry->queue   = queue;
        }
        if (key_of && !entry->key_of)
            entry->key_of = std::move(key_of);
        entry->handlers.RegisterType(worker_index, message_type, std::move(handler));
    }

    if (detail::NormalWorkerCount() == 0)
        ActivateSharded();
}

void NatsManager::ActivateSharded()
{
    if (!connected_.load(std::memory_order_acquire))
    {
        bool pending = false;
        {
            std::lock_guard<std::mutex> lock(sharded_mutex_);
            for (const auto& kv : sharded_subs_)
            {
                if (!kv.second->active.load(std::memory_order_acquire))
                {
                    pending = true;
                    break;
                }
            }
        }
        if (pending)
            gb::log::Warn(std::source_location::current(), "[NatsManager] NATS 未连接，{} 个分片订阅待连接后激活", sharded_subs_.size());
        return;
    }

    std::vector<std::shared_ptr<NatsShardSub>> pending;
    {
        std::lock_guard<std::mutex> lock(sharded_mutex_);
        for (auto& kv : sharded_subs_)
        {
            if (kv.second && !kv.second->active.load(std::memory_order_acquire))
                pending.push_back(kv.second);
        }
    }
    if (pending.empty())
        return;

    for (auto& sub : pending)
    {
        auto ctx         = std::make_unique<NatsSubCtx>();
        ctx->worker_index = 0;
        ctx->sub_id      = 0;
        ctx->shard_sub   = sub;

        // 登记表里存逻辑 subject/queue（与业务调用一致）；建立 NATS 订阅时转 wire 形态。
        const std::string wire_subject = gb::config::ClusterSubject(sub->subject);
        const std::string wire_queue   = gb::config::ClusterQueue(sub->queue);

        natsSubscription* nats_sub = nullptr;
        natsStatus        s        = NATS_OK;
        if (wire_queue.empty())
            s = natsConnection_Subscribe(&nats_sub, conn_, wire_subject.c_str(),
                                         &NatsManager::OnNatsSubMsg, ctx.get());
        else
            s = natsConnection_QueueSubscribe(&nats_sub, conn_, wire_subject.c_str(),
                                              wire_queue.c_str(),
                                              &NatsManager::OnNatsSubMsg, ctx.get());
        if (s != NATS_OK)
        {
            gb::log::Error(std::source_location::current(), "[NatsManager] sharded subscribe '{}'{} failed: {}",
                      wire_subject, wire_queue.empty() ? "" : " (queue=" + wire_queue + ")",
                      natsStatus_GetText(s));
            continue;
        }

        const size_t slots = sub->handlers.EntryCount();
        sub->active.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(sub_ctx_mutex_);
            sub_ctxs_.push_back(std::move(ctx));
        }
        gb::log::Info(std::source_location::current(), "[NatsManager] sharded-subscribed '{}'{} shards={}",
                 wire_subject, wire_queue.empty() ? "" : " queue='" + wire_queue + "'", slots);
    }
}

}
