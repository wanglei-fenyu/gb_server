module;

#include <source_location>
#include <string>
#include <atomic>
#include <mutex>
#include <utility>
#include <cstdint>
#include <sol/sol.hpp>
#include <nats/nats.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <array>
#include <unordered_map>
#include <memory>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <chrono>
#include <functional>
#include <random>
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
// 生命周期与连接：构造/析构、Connect/Disconnect、连接状态回调、Inbox 辅助。

namespace gb {

namespace
{
std::atomic<const NatsRuntimeHooks*> g_nats_hooks{nullptr};
const NatsRuntimeHooks               kEmptyNatsHooks{};
} // namespace

const NatsRuntimeHooks& GetNatsRuntimeHooks()
{
    const auto* p = g_nats_hooks.load(std::memory_order_acquire);
    return p ? *p : kEmptyNatsHooks;
}

void SetNatsRuntimeHooks(NatsRuntimeHooks hooks)
{
    // 进程启动时注入一次；对象常驻到进程结束（避免并发读取期间释放竞争）。
    auto* p = new NatsRuntimeHooks(std::move(hooks));
    g_nats_hooks.store(p, std::memory_order_release);
}

// 每 Worker 的 NATS 上下文（定义从接口单元移入实现单元，见 nats.cppm 注释）。
TLS_Nats& tlsNats()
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
    // 格式：_INBOX.W{idx}.{proc_token}.N{seq}；只解析 W 后紧跟的十进制数字。
    const auto wpos = inbox.find(".W");
    if (wpos == std::string::npos)
        return 0;
    size_t pos = wpos + 2;
    if (pos >= inbox.size() || inbox[pos] < '0' || inbox[pos] > '9')
        return 0;
    uint32_t idx = 0;
    while (pos < inbox.size() && inbox[pos] >= '0' && inbox[pos] <= '9')
        idx = idx * 10u + static_cast<uint32_t>(inbox[pos++] - '0');
    return idx;
}

std::string NatsManager::GenInbox()
{
    // 进程级随机令牌：NATS inbox 是全局主题，必须跨进程/跨主机唯一，
    // 否则不同进程会撞出同一个 _INBOX.W<x>.N<y>，请求回复互相串线。
    static const std::string kProcessToken = []() {
        std::random_device rd;
        const uint64_t     r1 = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        const uint64_t     r2 = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        return std::to_string(r1 ^ (r2 * 0x9e3779b97f4a7c15ULL));
    }();

    auto&   tls = tlsNats();
    const uint32_t wi  = static_cast<uint32_t>(detail::CurrentWorkerIndex());
    const uint64_t seq = tls.inbox_seq++;
    return "_INBOX.W" + std::to_string(wi) + "." + kProcessToken + ".N" + std::to_string(seq);
}

NatsManager::NatsManager() = default;

NatsManager::~NatsManager()
{
    Disconnect();
}

void NatsManager::OnNatsDisconnected(natsConnection* /*nc*/, void* /*closure*/)
{
    gb::log::Warn(std::source_location::current(), "[NatsManager] connection lost, auto-reconnecting...");
    gb::metrics::Metrics::Instance().Nats().OnDisconnected();
}

void NatsManager::OnNatsReconnected(natsConnection* /*nc*/, void* /*closure*/)
{
    gb::log::Info(std::source_location::current(), "[NatsManager] reconnected");
    gb::metrics::Metrics::Instance().Nats().OnReconnected();
}

void NatsManager::OnNatsClosed(natsConnection* /*nc*/, void* /*closure*/)
{
    gb::log::Error(std::source_location::current(), "[NatsManager] connection closed");
    gb::metrics::Metrics::Instance().Nats().SetConnected(false);
}

int NatsManager::Connect(const std::string& url)
{    if (connected_.load(std::memory_order_acquire))
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] already connected");
        return 0;
    }

    if (natsOptions_Create(&opts_) != NATS_OK)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] failed to create options");
        return -1;
    }
    if (natsOptions_SetURL(opts_, url.c_str()) != NATS_OK)
    {
        gb::log::Error(std::source_location::current(), "[NatsManager] failed to set URL: {}", url);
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
        gb::log::Error(std::source_location::current(), "[NatsManager] failed to connect to {}: {}",
                  url, natsStatus_GetText(s));
        natsOptions_Destroy(opts_);
        opts_  = nullptr;
        conn_ = nullptr;
        return -1;
    }

    connected_.store(true, std::memory_order_release);
    gb::metrics::Metrics::Instance().Nats().SetConnected(true);
    gb::log::Info(std::source_location::current(), "[NatsManager] connected to {} (cluster={})",
                  url, gb::config::ClusterName());
    return 0;
}

void NatsManager::Disconnect()
{
    if (!connected_.load(std::memory_order_acquire))
        return;

    connected_.store(false, std::memory_order_release);
    gb::metrics::Metrics::Instance().Nats().SetConnected(false);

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

    gb::log::Info(std::source_location::current(), "[NatsManager] disconnected");
}

}
