module;
#include <source_location>
#include <async_simple/coro/FutureAwaiter.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>

#include <atomic>
#include <functional>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <string>
#include <vector>
#include <cmath>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>
module gb.middleware.redis;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.trace;
import gb.net.base;
// 生命周期 / 自动重连：RedisConnection 核心状态机。

// ════════════════════════════════════════════════════════════════════════
// 生命周期
// ════════════════════════════════════════════════════════════════════════

RedisConnection::RedisConnection(Asio::io_context& io_ctx)
    : io_ctx_(io_ctx)
    , descriptor_(io_ctx_)
    , reconnect_timer_(io_ctx_)
    , life_(std::make_shared<LifeToken>())
{
}

RedisConnection::~RedisConnection()
{
    if (life_)
        life_->alive.store(false);
    SetConnectedState(false);
    manual_close_.store(true);

    // 停服阶段 4 的显式释放：调用方保证所属 IO 线程已停止（已 join），
    // 此时不需要也不能依赖 io_context 执行析构屏障，直接在析构线程清理。
    if (io_stopped_for_release_.load(std::memory_order_acquire))
    {
        DisconnectInternal();
        return;
    }

    // 关键：Disconnect() 与 IO 线程上已投递的任务都可能仍持有 this。
    // 析构前必须等待 IO 线程把已入队的任务跑完（io_context 为单线程驱动，
    // 一个 barrier 即可保证此前的 handler 全部结束），否则会与析构并发访问
    // 本对象成员导致 UAF / 段错误（实测 Redis C++ API 用例在 Disconnect 后
    // 立即析构连接时崩溃）。
    bool drained = true;
    const bool on_io_thread = io_ctx_.get_executor().running_in_this_thread();
    if (on_io_thread)
    {
        CancelReconnectOnIo();
    }
    else if (!io_ctx_.stopped())
    {
        auto done = std::make_shared<std::promise<void>>();
        auto fut  = done->get_future();
        Asio::post(io_ctx_, [this, done]() {
            CancelReconnectOnIo();
            done->set_value();
        });
        if (fut.wait_for(std::chrono::milliseconds(2000)) != std::future_status::ready)
        {
            drained = false;
            gb::log::Warn(std::source_location::current(), "[Redis] destructor barrier timeout for {}:{}", config_.host, config_.port);
        }
    }

    if (!drained)
    {
        // 超时兜底：IO 线程可能仍在运行 handler，不能释放 hiredis 上下文，
        // 只解除与本对象的关联，避免回调解引用已析构对象。
        if (async_ctx_ != nullptr)
        {
            async_ctx_->data    = nullptr;
            async_ctx_->ev.data = nullptr;
            async_ctx_          = nullptr;
        }
        ctx_alive_.store(false);
        return;
    }

    // IO 线程已静止：直接在析构线程完成释放（hiredis 已解除关联，descriptor_ 统一关 fd）。
    DisconnectInternal();
}

void RedisConnection::CompleteConnectChain(const std::shared_ptr<ConnectChain>& chain, bool ok, bool allow_reconnect)
{
    if (!chain || chain->done.exchange(true))
        return;
    SetConnectedState(ok);
    if (connect_state_ == chain)
        connect_state_.reset();
    if (ok)
    {
        if (reconnect_attempt_ > 0)
            gb::metrics::Metrics::Instance().Redis().OnReconnectSuccess();
        reconnect_attempt_ = 0;
        CancelReconnectOnIo();
    }
    try
    {
        chain->promise.set_value(ok);
    }
    catch (...)
    {
    }
    if (chain->on_done)
    {
        auto cb = std::move(chain->on_done);
        chain->on_done = nullptr;
        cb(ok);
    }
    if (!ok && allow_reconnect)
        MaybeScheduleReconnectOnIo();
}

bool RedisConnection::Connect(const RedisConfig& cfg)
{
    auto chain = std::make_shared<ConnectChain>();
    auto fut   = chain->promise.get_future();
    auto life  = life_;
    config_    = cfg;
    manual_close_.store(false);
    SetConnectedState(false);

    Asio::post(io_ctx_, [this, life, chain]() {
        if (!life->alive.load())
            return;
        CancelReconnectOnIo();
        reconnect_attempt_ = 0;
        if (ctx_alive_.load())
            DisconnectInternal();
        connect_state_ = chain;
        StartConnectChain(chain);
    });

    int timeout_ms = cfg.timeout_ms + 2000;
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) == std::future_status::ready)
    {
        return fut.get();
    }

    gb::log::Error(std::source_location::current(), "[Redis] Connect timeout after {}ms (fd never became writable)", timeout_ms);
    chain->done.store(true);
    FailConnect();
    return false;
}

void RedisConnection::ConnectAsync(const RedisConfig& cfg, std::function<void(bool)> on_done)
{
    auto chain = std::make_shared<ConnectChain>();
    chain->on_done = std::move(on_done);
    auto life  = life_;
    config_    = cfg;
    manual_close_.store(false);
    SetConnectedState(false);

    Asio::post(io_ctx_, [this, life, chain]() {
        if (!life->alive.load())
            return;
        CancelReconnectOnIo();
        reconnect_attempt_ = 0;
        if (ctx_alive_.load())
            DisconnectInternal();
        connect_state_ = chain;
        StartConnectChain(chain);
    });
}

void RedisConnection::SetAutoReconnect(bool enabled)
{
    auto_reconnect_.store(enabled);
    auto life = life_;
    Asio::post(io_ctx_, [this, life, enabled]() {
        if (!life || !life->alive.load())
            return;
        if (enabled)
        {
            if (!connected_.load())
                MaybeScheduleReconnectOnIo();
        }
        else
        {
            CancelReconnectOnIo();
            reconnect_attempt_ = 0;
        }
    });
}

void RedisConnection::Disconnect()
{
    manual_close_.store(true);
    bool was_connected = SetConnectedState(false);
    if (io_ctx_.get_executor().running_in_this_thread())
    {
        // 已在连接所属 IO 线程（例如命令回调内主动断开）：直接同步清理
        CancelReconnectOnIo();
        DisconnectInternal();
    }
    else
    {
        auto life = life_;
        auto done = std::make_shared<std::promise<void>>();
        auto fut  = done->get_future();
        Asio::post(io_ctx_, [this, life, done]() {
            if (life && life->alive.load())
            {
                CancelReconnectOnIo();
                DisconnectInternal();
            }
            done->set_value();
        });
        // 同步等待清理完成：保证 Disconnect() 返回后连接已真正关闭，
        // 调用方紧接着析构对象或复用时不会与 IO 线程竞争。
        if (fut.wait_for(std::chrono::milliseconds(1000)) != std::future_status::ready)
        {
            gb::log::Warn(std::source_location::current(), "[Redis] Disconnect barrier timeout for {}:{}", config_.host, config_.port);
        }
    }
    if (was_connected)
        gb::log::Info(std::source_location::current(), "Redis disconnected: {}:{}", config_.host, config_.port);
}

void RedisConnection::ReleaseOnStoppedIo()
{
    io_stopped_for_release_.store(true, std::memory_order_release);
}

// ════════════════════════════════════════════════════════════════════════
// 自动重连（仅在连接所属 IO 线程执行）
// ════════════════════════════════════════════════════════════════════════

bool RedisConnection::SetConnectedState(bool value)
{
    const bool prev = connected_.exchange(value);
    if (prev != value)
    {
        // 进程内已连接 Redis 连接总数（连接池可能持有多个连接）
        static std::atomic<int64_t> connected_count{0};
        const int64_t now = value
            ? connected_count.fetch_add(1, std::memory_order_relaxed) + 1
            : connected_count.fetch_sub(1, std::memory_order_relaxed) - 1;
        gb::metrics::Metrics::Instance().Redis().SetConnected(static_cast<size_t>(now));
    }
    return prev;
}

void RedisConnection::CancelReconnectOnIo()
{
    if (reconnect_pending_)
        reconnect_timer_.cancel();
    reconnect_pending_ = false;
}

void RedisConnection::MaybeScheduleReconnectOnIo()
{
    if (!auto_reconnect_.load() || manual_close_.load() || connected_.load())
        return;
    if (reconnect_pending_ || connect_state_)
        return;
    if (!life_ || !life_->alive.load() || io_ctx_.stopped())
        return;

    const int shift = static_cast<int>(std::min<uint32_t>(reconnect_attempt_, 5));
    const int delay = std::min(kReconnectMaxDelayMs, kReconnectInitialDelayMs << shift);
    ++reconnect_attempt_;
    reconnect_pending_ = true;
    reconnect_timer_.expires_after(std::chrono::milliseconds(delay));

    auto life = life_;
    gb::log::Info(std::source_location::current(), "[Redis] reconnect scheduled in {}ms (attempt {}) {}:{}",
             delay, reconnect_attempt_, config_.host, config_.port);
    reconnect_timer_.async_wait([this, life](const Asio::error_code& ec) {
        if (ec || !life || !life->alive.load())
            return;
        TryReconnectOnIo();
    });
}

void RedisConnection::TryReconnectOnIo()
{
    reconnect_pending_ = false;
    if (!life_ || !life_->alive.load() || !auto_reconnect_.load() || manual_close_.load())
        return;
    if (connected_.load() || connect_state_)
        return;

    gb::metrics::Metrics::Instance().Redis().OnReconnectAttempt();
    gb::log::Info(std::source_location::current(), "[Redis] reconnecting {}:{} (attempt {})",
             config_.host, config_.port, reconnect_attempt_);
    if (ctx_alive_.load() || async_ctx_ != nullptr)
        DisconnectInternal();

    auto chain = std::make_shared<ConnectChain>();
    connect_state_ = chain;
    StartConnectChain(chain);
}
