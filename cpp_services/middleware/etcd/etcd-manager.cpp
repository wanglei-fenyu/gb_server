module;

#include <source_location>
#include <string>
#include <vector>
#include <atomic>
#include <memory>
#include <mutex>
#include <functional>
#include <utility>
#include <stdexcept>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/coro/Lazy.h>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <coroutine>
#include <exception>
#include <optional>
module gb.middleware.etcd;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
// 私有工具与连接管理：客户端访问、阻塞调用封装、错误映射、Connect/Disconnect。

namespace gb {

namespace
{
std::atomic<const EtcdRuntimeHooks*> g_etcd_hooks{nullptr};

const EtcdRuntimeHooks& DefaultEtcdHooks()
{
    static const EtcdRuntimeHooks kDefault = []() {
        EtcdRuntimeHooks h;
        // 默认无 Worker：主投递器内联执行（测试/离线工具语义）。
        h.main_poster = []() -> EtcdPoster {
            return [](std::function<void()> fn) {
                if (fn)
                    fn();
                return true;
            };
        };
        return h;
    }();
    return kDefault;
}
} // namespace

const EtcdRuntimeHooks& GetEtcdRuntimeHooks()
{
    const auto* p = g_etcd_hooks.load(std::memory_order_acquire);
    return p ? *p : DefaultEtcdHooks();
}

void SetEtcdRuntimeHooks(EtcdRuntimeHooks hooks)
{
    // 进程启动时注入一次；对象常驻到进程结束（避免并发读取期间释放竞争）。
    auto* p = new EtcdRuntimeHooks(std::move(hooks));
    g_etcd_hooks.store(p, std::memory_order_release);
}

// ────────────────────────────────────────────────────────────────────────
// 私有工具
// ────────────────────────────────────────────────────────────────────────
EtcdManager::SyncClientPtr EtcdManager::GetClient()
{
    std::lock_guard<std::mutex> lock(client_mutex_);
    return client_;
}

/// 在 EtcdManager 自有线程池（op_pool_，单线程）上执行阻塞调用。
/// op_pool_ 单线程天然串行访问 SyncClient（etcd-cpp-apiv3 未声明并发安全），
/// 无需互斥锁。连接不可用（client 为 null）时快速失败。
async_simple::coro::Lazy<etcd::Response> EtcdManager::RunOp(SyncClientPtr client,
                                                            RawOpFn op)
{
    if (!client)
    {
        gb::log::Warn(std::source_location::current(), "[EtcdManager] operation while disconnected");
        throw std::runtime_error("etcd disconnected");
    }
    // 在 EtcdManager 自有线程池执行后自动回投到发起 Worker 线程。
    // 不使用全局 ThreadPoolScheduler —— 那是游戏业务重型计算专用资源。
    co_return co_await EtcdPoolAwaiter<etcd::Response>(
        op_pool_,
        [client, op]() -> etcd::Response {
            return op(*client);
        });
}

/// 库错误码 → EtcdError 码。
int EtcdManager::MapError(int code)
{
    switch (code)
    {
    case 0:                                 return EtcdError::OK;
    case 5:                                 return EtcdError::KeyNotFound;   // gRPC NOT_FOUND 错误码
    case EtcdError::KeyNotFound:            return EtcdError::KeyNotFound;
    case EtcdError::CompareFailed:          return EtcdError::CompareFailed;
    case EtcdError::KeyAlreadyExists:       return EtcdError::KeyAlreadyExists;
    case EtcdError::Cancelled:              return EtcdError::Cancelled;
    case 600:                               return EtcdError::RequestFailed; // 库内网络异常
    default:                                return EtcdError::RequestFailed;
    }
}

// ────────────────────────────────────────────────────────────────────────
// 连接管理
// ────────────────────────────────────────────────────────────────────────

int EtcdManager::Connect(const std::string& url)
{
    if (url.empty())
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] Connect: empty url");
        return -1;
    }

    // 幂等：已连接到同一 url 则直接返回，不重建连接。
    // 多 Worker 各自 InitLua 时都会调用 Connect；若每次都断开重建，
    // 后到的 Connect 会拆掉先到的连接，打断在途 gRPC 请求（写已送达但响应丢失）。
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (client_ && connected_.load(std::memory_order_relaxed) && connected_url_ == url)
            return 0;
    }

    // 已连接到其他 url 则先完整断开（取消 Watch/KeepAlive），避免旧连接残留
    if (connected_.load(std::memory_order_acquire))
        Disconnect();

    std::lock_guard<std::mutex> lock(client_mutex_);
    try
    {
        auto client = std::make_shared<etcd::SyncClient>(url);
        client_         = client;
        connected_url_  = url;
        connected_.store(true, std::memory_order_release);
        gb::metrics::Metrics::Instance().Etcd().SetConnected(true);
        gb::log::Info(std::source_location::current(), "[EtcdManager] connected to {}", url);
        return 0;
    }
    catch (const std::exception& e)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] Connect failed: {}", e.what());
        client_.reset();
        connected_url_.clear();
        connected_.store(false, std::memory_order_release);
        gb::metrics::Metrics::Instance().Etcd().OnConnectFailure();
        return -1;
    }
}

void EtcdManager::Disconnect()
{
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (!client_)
            return;
    }

    // 1. 取消全部 Watch（join 内部线程）
    {
        std::vector<std::shared_ptr<WatchCtx>> ctxs;
        {
            std::lock_guard<std::mutex> lock(watch_mutex_);
            for (auto& kv : watches_)
                ctxs.push_back(kv.second);
            watches_.clear();
        }
        for (auto& ctx : ctxs)
        {
            if (ctx->watcher)
                ctx->watcher->Cancel();
            ctx->watcher.reset();
        }
        gb::log::Info(std::source_location::current(), "[EtcdManager] cancelled {} watcher(s)", ctxs.size());
    }

    // 2. 取消全部 KeepAlive（join 刷新线程）
    {
        std::vector<std::shared_ptr<etcd::KeepAlive>> kas;
        {
            std::lock_guard<std::mutex> lock(keepalive_mutex_);
            for (auto& kv : keepalives_)
                kas.push_back(kv.second);
            keepalives_.clear();
        }
        for (auto& ka : kas)
        {
            try
            {
                ka->Cancel();
            }
            catch (const std::exception& e)
            {
                gb::log::Warn(std::source_location::current(), "[EtcdManager] KeepAlive cancel: {}", e.what());
            }
        }
        gb::log::Info(std::source_location::current(), "[EtcdManager] cancelled {} keepalive(s)", kas.size());
    }

    // 3. 释放连接（此时无 Watch/KeepAlive 线程引用）
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        client_.reset();
        connected_url_.clear();
        connected_.store(false, std::memory_order_release);
        gb::metrics::Metrics::Instance().Etcd().SetConnected(false);
    }
    gb::log::Info(std::source_location::current(), "[EtcdManager] disconnected");
}

void EtcdManager::Shutdown()
{
    Disconnect();
}

EtcdManager::~EtcdManager()
{
    if (connected_.load(std::memory_order_acquire))
        Disconnect();
}

} // namespace gb
