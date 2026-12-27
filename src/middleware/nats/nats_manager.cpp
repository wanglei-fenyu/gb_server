#include "middleware/nats/nats_manager.h"
#include "middleware/nats/nats_shard_dispatch.h"
#include "log/log.h"
#include "network/manager/network_manager.h"
#include "observability/metrics.h"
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
    std::vector<uint8_t> payload(sizeof(meta));
    std::memcpy(payload.data(), &meta, sizeof(meta));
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

    auto& reg = gb::metrics::Registry::Instance();
    if (s == NATS_OK)
        reg.Inc("gb_nats_messages_published_total");
    else
        reg.Inc("gb_nats_messages_dropped_total");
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

// ── Inbox 辅助 ────────────────────────────────────────────────────

bool NatsManager::IsNatsInbox(const std::string& subject)
{
    return subject.size() > 6 && subject[0] == '_' &&
           subject.compare(0, 6, "_INBOX") == 0;
}

uint32_t NatsManager::ParseInboxWorkerIndex(const std::string& inbox)
{
    // 格式：_INBOX.W{idx}.N{seq}
    auto wpos = inbox.find(".W");
    if (wpos == std::string::npos) return 0;
    wpos += 2; // 跳过 ".W"
    auto npos = inbox.find(".N", wpos);
    if (npos == std::string::npos) return 0;
    return static_cast<uint32_t>(
        std::stoul(inbox.substr(wpos, npos - wpos)));
}

std::string NatsManager::GenInbox()
{
    auto& tls = tlsNats();
    uint32_t wi = 0;
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur)
        wi = cur->GetIndex();
    uint64_t seq = tls.inbox_seq++;
    return "_INBOX.W" + std::to_string(wi) + ".N" + std::to_string(seq);
}

// ── 进程级分片订阅 ───────────────────────────────────────────────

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

namespace
{

std::string ShardSubMapKey(const std::string& queue, const std::string& subject)
{
    return queue + '\x1f' + subject;
}

} // namespace

void NatsManager::RegisterShardSlot(const std::string& subject,
                                    const std::string& queue,
                                    size_t             worker_index,
                                    NatsShardKeyFn     key_of,
                                    NatsHandler        handler)
{
    if (worker_index >= kMaxWorkerSlots)
    {
        LOG_ERROR("[NatsManager] RegisterShardSlot '{}' worker_index {} out of range (max {})",
                  subject, worker_index, kMaxWorkerSlots - 1);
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
    if (WorkerManager::Instance()->NormalWorkerCount() == 0)
        ActivateSharded();
}

void NatsManager::RegisterShardTypeHandler(const std::string& subject,
                                           const std::string& queue,
                                           size_t             worker_index,
                                           uint32_t           message_type,
                                           NatsHandler        handler,
                                           NatsShardKeyFn     key_of)
{
    if (worker_index >= kMaxWorkerSlots)
    {
        LOG_ERROR("[NatsManager] RegisterShardTypeHandler '{}' worker_index {} out of range (max {})",
                  subject, worker_index, kMaxWorkerSlots - 1);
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

    if (WorkerManager::Instance()->NormalWorkerCount() == 0)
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
            LOG_WARN("[NatsManager] NATS 未连接，{} 个分片订阅待连接后激活", sharded_subs_.size());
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

        natsSubscription* nats_sub = nullptr;
        natsStatus        s        = NATS_OK;
        if (sub->queue.empty())
            s = natsConnection_Subscribe(&nats_sub, conn_, sub->subject.c_str(),
                                         &NatsManager::OnNatsSubMsg, ctx.get());
        else
            s = natsConnection_QueueSubscribe(&nats_sub, conn_, sub->subject.c_str(),
                                              sub->queue.c_str(),
                                              &NatsManager::OnNatsSubMsg, ctx.get());
        if (s != NATS_OK)
        {
            LOG_ERROR("[NatsManager] sharded subscribe '{}'{} failed: {}",
                      sub->subject, sub->queue.empty() ? "" : " (queue=" + sub->queue + ")",
                      natsStatus_GetText(s));
            continue;
        }

        const size_t slots = sub->handlers.EntryCount();
        sub->active.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(sub_ctx_mutex_);
            sub_ctxs_.push_back(std::move(ctx));
        }
        LOG_INFO("[NatsManager] sharded-subscribed '{}'{} shards={}",
                 sub->subject, sub->queue.empty() ? "" : " queue='" + sub->queue + "'", slots);
    }
}

// ── 生命周期 ────────────────────────────────────────────────────────

NatsManager::NatsManager() = default;

NatsManager::~NatsManager()
{
    Disconnect();
}

void NatsManager::AsyncRequest(const std::string&          subject,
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
    auto payload = detail::BuildPayload(meta, data);
    natsStatus pub_status = detail::PublishMessage(conn_, subject, inbox, payload);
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
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur)
    {
        int64_t timer_id = cur->GetTimerManager()->RegisterTimer(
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
            },
            false);

        auto& tls = tlsNats();
        auto it = tls.pending.find(inbox);
        if (it != tls.pending.end())
            it->second.timer_id = timer_id;
    }
}

void NatsManager::OnNatsDisconnected(natsConnection* /*nc*/, void* /*closure*/)
{
    LOG_WARN("[NatsManager] connection lost, auto-reconnecting...");
    auto& reg = gb::metrics::Registry::Instance();
    reg.SetGauge("gb_nats_connected", 0);
    reg.Inc("gb_nats_disconnects_total");
}

void NatsManager::OnNatsReconnected(natsConnection* /*nc*/, void* /*closure*/)
{
    LOG_INFO("[NatsManager] reconnected");
    auto& reg = gb::metrics::Registry::Instance();
    reg.SetGauge("gb_nats_connected", 1);
    reg.Inc("gb_nats_reconnects_total");
}

void NatsManager::OnNatsClosed(natsConnection* /*nc*/, void* /*closure*/)
{
    LOG_ERROR("[NatsManager] connection closed");
    gb::metrics::Registry::Instance().SetGauge("gb_nats_connected", 0);
}

int NatsManager::Connect(const std::string& url)
{    if (connected_.load(std::memory_order_acquire))
    {
        LOG_WARN("[NatsManager] already connected");
        return 0;
    }

    if (natsOptions_Create(&opts_) != NATS_OK)
    {
        LOG_ERROR("[NatsManager] failed to create options");
        return -1;
    }
    if (natsOptions_SetURL(opts_, url.c_str()) != NATS_OK)
    {
        LOG_ERROR("[NatsManager] failed to set URL: {}", url);
        natsOptions_Destroy(opts_);
        opts_ = nullptr;
        return -1;
    }

    // 启用 cnats 内置自动重连：无限重试、2s 基础退避 + 抖动，断线期间发布由库缓冲
    natsOptions_SetAllowReconnect(opts_, true);
    natsOptions_SetMaxReconnect(opts_, -1);
    natsOptions_SetReconnectWait(opts_, 2000);
    natsOptions_SetReconnectJitter(opts_, 500, 2000);
    natsOptions_SetDisconnectedCB(opts_, &NatsManager::OnNatsDisconnected, this);
    natsOptions_SetReconnectedCB(opts_, &NatsManager::OnNatsReconnected, this);
    natsOptions_SetClosedCB(opts_, &NatsManager::OnNatsClosed, this);

    natsStatus s = natsConnection_Connect(&conn_, opts_);
    if (s != NATS_OK)
    {
        LOG_ERROR("[NatsManager] failed to connect to {}: {}",
                  url, natsStatus_GetText(s));
        natsOptions_Destroy(opts_);
        opts_  = nullptr;
        conn_ = nullptr;
        return -1;
    }

    connected_.store(true, std::memory_order_release);
    gb::metrics::Registry::Instance().SetGauge("gb_nats_connected", 1);
    LOG_INFO("[NatsManager] connected to {}", url);
    return 0;
}

void NatsManager::Disconnect()
{
    if (!connected_.load(std::memory_order_acquire))
        return;

    connected_.store(false, std::memory_order_release);
    gb::metrics::Registry::Instance().SetGauge("gb_nats_connected", 0);

    // 关闭 nats 连接。这会停止所有内部 IO 线程并
    // 自动取消所有订阅。返回后不再有任何回调触发
    // （nats.c 的保证）。
    if (conn_)
    {
        natsConnection_Close(conn_);
        conn_ = nullptr;
    }
    if (opts_)
    {
        natsOptions_Destroy(opts_);
        opts_ = nullptr;
    }

    // 释放所有 NatsSubCtx 分配 —— 此后不再有回调触发。
    {
        std::lock_guard<std::mutex> lock(sub_ctx_mutex_);
        sub_ctxs_.clear();
    }
    // 释放分片订阅槽位（释放 Lua 处理器引用须早于 Lua 状态销毁）
    {
        std::lock_guard<std::mutex> lock(sharded_mutex_);
        sharded_subs_.clear();
    }

    // 趁 Lua 状态仍然存活时释放 thread_local 中的 Lua 处理器引用。
    // 若留到线程/进程销毁时再释放，
    // sol::main_function 析构函数会在已销毁的
    // Lua 状态上执行 unref（静态销毁时访问违例）。
    {
        auto& tls = tlsNats();
        tls.subs.clear();
        tls.pending.clear();
    }

    LOG_INFO("[NatsManager] disconnected");
}

// ── 发布 ──────────────────────────────────────────────────────────

void NatsManager::Publish(const std::string&       subject,
                          const Meta&              meta,
                          const std::vector<uint8_t>& data)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        LOG_WARN("[NatsManager] Publish while disconnected, dropping");
        gb::metrics::Registry::Instance().Inc("gb_nats_messages_dropped_total");
        return;
    }

    auto payload = detail::BuildPayload(meta, data);

    natsStatus s = detail::PublishMessage(conn_, subject, {}, payload);

    if (s != NATS_OK)
        LOG_ERROR("[NatsManager] Publish '{}' failed: {}", subject,
                  natsStatus_GetText(s));
}

void NatsManager::Publish(const std::string&       subject,
                           const Meta&              meta,
                           const google::protobuf::Message& msg)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        LOG_WARN("[NatsManager] Publish while disconnected, dropping");
        gb::metrics::Registry::Instance().Inc("gb_nats_messages_dropped_total");
        return;
    }

    std::string proto_data;
    if (!msg.SerializeToString(&proto_data))
    {
        LOG_ERROR("[NatsManager] Publish proto serialization failed");
        return;
    }
    std::vector<uint8_t> body(proto_data.begin(), proto_data.end());
    auto payload = detail::BuildPayload(meta, body);

    natsStatus s = detail::PublishMessage(conn_, subject, {}, payload);

    if (s != NATS_OK)
        LOG_ERROR("[NatsManager] Publish proto '{}' failed: {}", subject,
                  natsStatus_GetText(s));
}

// ── 订阅 ────────────────────────────────────────────────────────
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
        LOG_ERROR("[NatsManager] QueueSubscribe '{}' failed: queue name is empty", subject);
        return;
    }
    SubscribeInternal(subject, queue, std::move(handler));
}

void NatsManager::SubscribeInternal(const std::string& subject, const std::string& queue,
                                    NatsHandler handler)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        LOG_ERROR("[NatsManager] Subscribe before Connect");
        return;
    }

    // 为每条订阅分配唯一 ID，并捕获当前 Worker 索引
    uint32_t wi = 0;
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur)
        wi = cur->GetIndex();

    const uint64_t sub_id = next_sub_id_.fetch_add(1, std::memory_order_relaxed);

    // 把处理器存入该 Worker 的 thread_local 存储（无锁，按订阅 ID 索引）
    tlsNats().subs[sub_id] = std::move(handler);

    // 分配 nats.c 会回传给 OnNatsSubMsg 的
    // 每订阅上下文。在连接关闭后的 Disconnect() 中释放。
    auto ctx = std::make_unique<NatsSubCtx>();
    ctx->worker_index = wi;
    ctx->sub_id       = sub_id;

    natsSubscription* nats_sub = nullptr;
    natsStatus s = NATS_OK;
    if (queue.empty())
    {
        s = natsConnection_Subscribe(
            &nats_sub, conn_, subject.c_str(),
            &NatsManager::OnNatsSubMsg, ctx.get());
    }
    else
    {
        s = natsConnection_QueueSubscribe(
            &nats_sub, conn_, subject.c_str(), queue.c_str(),
            &NatsManager::OnNatsSubMsg, ctx.get());
    }

    if (s != NATS_OK)
    {
        LOG_ERROR("[NatsManager] {} '{}'{} failed: {}",
                  queue.empty() ? "Subscribe" : "QueueSubscribe", subject,
                  queue.empty() ? "" : " (queue=" + queue + ")",
                  natsStatus_GetText(s));
        tlsNats().subs.erase(sub_id);
        return;
    }

    // 跟踪上下文，便于 Disconnect 释放
    {
        std::lock_guard<std::mutex> lock(sub_ctx_mutex_);
        sub_ctxs_.push_back(std::move(ctx));
    }

    if (queue.empty())
        LOG_INFO("[NatsManager] subscribed to '{}' (worker {})", subject, wi);
    else
        LOG_INFO("[NatsManager] queue-subscribed to '{}' queue='{}' (worker {})",
                 subject, queue, wi);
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
        LOG_WARN("[NatsManager] Request while disconnected");
        gb::metrics::Registry::Instance().Inc("gb_nats_messages_dropped_total");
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
        LOG_ERROR("[NatsManager] inbox subscribe failed: {}",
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
    natsStatus pubStatus = detail::PublishMessage(conn_, subject, inbox, payload);
    if (pubStatus != NATS_OK)
    {
        LOG_ERROR("[NatsManager] PublishRequest failed: {}",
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
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (cur)
    {
        int64_t timer_id = cur->GetTimerManager()->RegisterTimer(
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
            },
            false /* 一次性 */);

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

// ── 回复 ────────────────────────────────────────────────────────────

void NatsManager::Reply(const std::string&       reply_to,
                        const Meta&              meta,
                        const std::vector<uint8_t>& data)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        LOG_WARN("[NatsManager] Reply while disconnected");
        return;
    }

    auto payload = detail::BuildPayload(meta, data);
    natsStatus s = detail::PublishMessage(conn_, reply_to, {}, payload);

    if (s != NATS_OK)
        LOG_ERROR("[NatsManager] Reply to '{}' failed: {}", reply_to,
                  natsStatus_GetText(s));
}

void NatsManager::Reply(const std::string&       reply_to,
                         const Meta&              meta,
                         const google::protobuf::Message& msg)
{
    if (!connected_.load(std::memory_order_acquire))
    {
        LOG_WARN("[NatsManager] Reply while disconnected");
        return;
    }

    std::string proto_data;
    if (!msg.SerializeToString(&proto_data))
    {
        LOG_ERROR("[NatsManager] Reply proto serialization failed");
        return;
    }
    std::vector<uint8_t> body(proto_data.begin(), proto_data.end());
    auto payload = detail::BuildPayload(meta, body);

    natsStatus s = detail::PublishMessage(conn_, reply_to, {}, payload);

    if (s != NATS_OK)
        LOG_ERROR("[NatsManager] Reply proto to '{}' failed: {}", reply_to,
                  natsStatus_GetText(s));
}

// ══════════════════════════════════════════════════════════════════════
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
        if (payload.size() < sizeof(Meta))
        {
            gb::metrics::Registry::Instance().Inc(
                "gb_nats_messages_dropped_total", {{"reason", "invalid_meta"}});
            LOG_WARN("[NatsManager] sharded message '{}' has invalid meta ({} bytes)",
                     subject, payload.size());
            return;
        }
        std::memcpy(&meta, payload.data(), sizeof(Meta));
        body.assign(payload.begin() + sizeof(Meta), payload.end());

        // 老消息没在 Meta 里带 player_id 时按主题登记的身份补全器补齐；
        // 补齐后仍由 Router 统一决策，NatsManager 不再自己算分片。
        const uint64_t player_id = CompleteShardPlayerId(meta, body, sub->key_of);

        const size_t target = ResolveShardWorkerIndex(
            NetworkManager::Instance()->GetRouter(), meta.type, player_id,
            WorkerManager::Instance()->NormalWorkerCount());
        if (target == Router::kInvalidWorkerIndex)
        {
            // Stateful 未绑定实体等：Router 判定丢弃，绝不回退主线程，
            // 否则又会出现「先投错线程、再查实体表转发」的补丁逻辑。
            gb::metrics::Registry::Instance().Inc(
                "gb_nats_messages_dropped_total", {{"reason", "no_worker"}});
            LOG_DEBUG("[NatsManager] sharded message '{}' type {} player {} has no worker",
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
            LOG_DEBUG("[NatsManager] no sharded handler for '{}' target worker {}", subject, target);
            return;
        }
        WorkerManager::Instance()->PostToWorker(
            target, [handler, meta, body = std::move(body), reply_to, trace_id]() {
                gb::trace::ScopedTrace trace_scope(trace_id);
                (*handler)(meta, body, reply_to);
            });
        return;
    }

    // 路由到订阅所在的 Worker 线程
    WorkerManager::Instance()->PostToWorker(
        static_cast<size_t>(worker_index),
        [sub_id, subject, reply_to, payload, trace_id]() {
            // 还原发布方 trace 上下文，处理器及其嵌套发布/日志自动继承
            gb::trace::ScopedTrace trace_scope(trace_id);
            auto& tls = tlsNats();
            auto it = tls.subs.find(sub_id);
            if (it == tls.subs.end())
            {
                LOG_DEBUG("[NatsManager] no handler for subscription {} (subject '{}')",
                          sub_id, subject);
                return;
            }
            Meta meta{};
            std::vector<uint8_t> body;
            if (payload.size() >= sizeof(Meta))
            {
                std::memcpy(&meta, payload.data(), sizeof(Meta));
                body.assign(payload.begin() + sizeof(Meta), payload.end());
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
    WorkerManager::Instance()->PostToWorker(
        static_cast<size_t>(worker_index),
        [inbox, payload, no_responders, trace_id]() {
            gb::trace::ScopedTrace trace_scope(trace_id);
            auto& tls = tlsNats();
            auto it = tls.pending.find(inbox);
            if (it == tls.pending.end())
                return;  // 请求已超时

            // 取消超时定时器
            if (it->second.timer_id >= 0)
            {
                auto cur = WorkerManager::Instance()->GetCurWorker();
                if (cur)
                    cur->GetTimerManager()->UnRegisterTimer(
                        it->second.timer_id);
            }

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
            if (payload.size() >= sizeof(Meta))
            {
                std::memcpy(&meta, payload.data(), sizeof(Meta));
                body.assign(payload.begin() + sizeof(Meta), payload.end());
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

NAMESPACE_END
