module;

#include <source_location>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <utility>
#include <cstdint>
#include <nats/nats.h>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/coro/Lazy.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <array>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <functional>
#include <tuple>
#include <type_traits>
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
// 请求-响应：AsyncRequest 回调版与 RequestRaw 协程版。

namespace gb {void NatsManager::AsyncRequest(const std::string&          subject,
                               const Meta&                 meta,
                               const std::vector<uint8_t>& data,
                               RequestCallback             callback,
                               std::chrono::milliseconds   timeout)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        if (callback)
            callback(NatsError::Disconnected, {});
        return;
    }

    // ── 1. 生成带 worker_index 的唯一 inbox ────────────────
    std::string inbox = GenInbox();

    // ── 2. 订阅 inbox ─────────────────────────────────────
    natsSubscription* nats_sub = nullptr;
    natsStatus sub_status = natsConnection_Subscribe(
        &nats_sub, conn_, inbox.c_str(),
        &NatsManager::OnNatsInboxMsg, nullptr);
    if (sub_status != NATS_OK)
    {
        if (callback)
            callback(NatsError::SubscribeFailed, {});
        return;
    }
    natsSubscription_AutoUnsubscribe(nats_sub, 1);

    // ── 3. 把回调存入 thread_local 待处理映射 ──────────────
    {
        auto& tls = tlsNats();
        TLS_Nats::PendingRequest pr;
        pr.callback = std::make_shared<RequestCallback>(std::move(callback));
        pr.nats_sub = nats_sub;
        tls.pending[inbox] = std::move(pr);
    }

    // ── 4. PublishRequest（发布请求）─────────────────────────────────────────
    // subject 为逻辑名需前置集群；inbox 是 _INBOX 线上主题，原样使用。
    auto payload = detail::BuildPayload(meta, data);
    natsStatus pub_status = detail::PublishMessage(
        conn_, gb::config::ClusterSubject(subject), inbox, payload);
    if (pub_status != NATS_OK)
    {
        auto& tls = tlsNats();
        auto it = tls.pending.find(inbox);
        if (it != tls.pending.end())
        {
            if (it->second.nats_sub)
            {
                natsSubscription_Destroy(it->second.nats_sub);
                it->second.nats_sub = nullptr;
            }

            auto cb = std::move(it->second.callback);
            tls.pending.erase(it);
            if (cb && *cb)
                (*cb)(NatsError::RequestFailed, {});
        }
        return;
    }

    // ── 5. 在发起请求的 Worker 的 TimerManager 上注册超时定时器 ──
    const int64_t timer_id = detail::RegisterTimer(
        timeout,
        [inbox]() {
            auto& tls = tlsNats();
            auto it = tls.pending.find(inbox);
            if (it == tls.pending.end())
                return;

            natsSubscription_Unsubscribe(it->second.nats_sub);
            natsSubscription_Destroy(it->second.nats_sub);

            auto promise = std::move(it->second.promise);
            auto callback = std::move(it->second.callback);
            tls.pending.erase(it);

            if (promise)
                promise->setValue(
                    NatsResult<std::vector<uint8_t>>{NatsError::Timeout});
            if (callback && *callback)
                (*callback)(NatsError::Timeout, {});
        });
    if (timer_id >= 0)
    {
        auto& tls = tlsNats();
        auto it = tls.pending.find(inbox);
        if (it != tls.pending.end())
            it->second.timer_id = timer_id;
    }
}

// ── RequestRaw（协程）──────────────────────────────────────────
//
// 1. 生成内嵌当前 worker_index 的 inbox 名。
// 2. 订阅 inbox（OnNatsInboxMsg 从 inbox 名解析 worker_index，
//    无需每订阅闭包）。
// 3. 把 promise 存入 thread_local 待处理映射。
// 4. 以 inbox 作为回复主题执行 PublishRequest。
// 5. 在该 Worker 的 TimerManager 上注册超时。
//
// 响应处理器（由 OnNatsInboxMsg 投递到 Worker 队列）
// 与超时定时器（由 Worker 的 TimerManager::Update 触发）
// 都在同一个 Worker 线程上执行 → 二者顺序运行，因此
// 后执行的总是发现待处理条目已被移除。
// 无需原子完成标志。

async_simple::coro::Lazy<NatsResult<std::vector<uint8_t>>>
NatsManager::RequestRaw(const std::string&          subject,
                        const Meta&                 meta,
                        const std::vector<uint8_t>& data,
                        std::chrono::milliseconds   timeout)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] Request while disconnected");
        gb::metrics::Metrics::Instance().Nats().OnDropped();
        co_return NatsResult<std::vector<uint8_t>>{NatsError::Disconnected};
    }

    // ── 1. 生成带 worker_index 的唯一 inbox ────────────────
    std::string inbox = GenInbox();

    // ── 2. 订阅 inbox ─────────────────────────────────────
    natsSubscription* nats_sub = nullptr;
    natsStatus subStatus = natsConnection_Subscribe(
        &nats_sub, conn_, inbox.c_str(),
        &NatsManager::OnNatsInboxMsg, nullptr);
    if (subStatus != NATS_OK)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] inbox subscribe failed: {}",
                  natsStatus_GetText(subStatus));
        co_return NatsResult<std::vector<uint8_t>>{NatsError::SubscribeFailed};
    }
    natsSubscription_AutoUnsubscribe(nats_sub, 1);

    // ── 3. promise → thread_local 待处理映射 ─────────────────────
    auto promise = std::make_shared<
        async_simple::Promise<NatsResult<std::vector<uint8_t>>>>();
    auto future = promise->getFuture();

    {
        auto& tls = tlsNats();
        TLS_Nats::PendingRequest pr;
        pr.promise   = promise;
        pr.nats_sub = nats_sub;
        tls.pending[inbox] = std::move(pr);
    }

    // ── 4. PublishRequest（发布请求）─────────────────────────────────────────
    auto payload = detail::BuildPayload(meta, data);
    natsStatus pubStatus = detail::PublishMessage(
        conn_, gb::config::ClusterSubject(subject), inbox, payload);
    if (pubStatus != NATS_OK)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] PublishRequest failed: {}",
                  natsStatus_GetText(pubStatus));
        // 清理 —— 同一 Worker 线程，无竞争
        auto& tls = tlsNats();
        auto it = tls.pending.find(inbox);
        if (it != tls.pending.end())
        {
            natsSubscription_Destroy(it->second.nats_sub);
            tls.pending.erase(it);
        }
        co_return NatsResult<std::vector<uint8_t>>{NatsError::RequestFailed};
    }

    // ── 5. 在发起请求的 Worker 的 TimerManager 上注册超时定时器 ──
    const int64_t timer_id = detail::RegisterTimer(
        timeout,
        [inbox]() {
            auto& tls = tlsNats();
            auto it = tls.pending.find(inbox);
            if (it == tls.pending.end())
                return;  // 响应已处理

            // 取消订阅并销毁订阅对象
            natsSubscription_Unsubscribe(it->second.nats_sub);
            natsSubscription_Destroy(it->second.nats_sub);

            // 以超时错误结束
            auto promise = std::move(it->second.promise);
            tls.pending.erase(it);
            promise->setValue(
                NatsResult<std::vector<uint8_t>>{NatsError::Timeout});
        });
    if (timer_id >= 0)
    {
        // 把 timer_id 存入待处理条目
        auto& tls = tlsNats();
        auto it = tls.pending.find(inbox);
        if (it != tls.pending.end())
            it->second.timer_id = timer_id;
    }

    // ── 6. 挂起等待 ──────────────────────────────────────────────────
    auto result = co_await std::move(future);
    co_return result;
}

}
