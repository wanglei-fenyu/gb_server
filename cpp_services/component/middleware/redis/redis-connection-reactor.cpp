module;
#include <source_location>
#include <async_simple/coro/FutureAwaiter.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>

#include <string>
#include <vector>
#include <functional>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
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
// 底层基础设施：hiredis 异步 API + Boost.Asio reactor 适配。

// ════════════════════════════════════════════════════════════════════════
// 底层基础设施 — hiredis 异步 API + Boost.Asio reactor 适配
// ════════════════════════════════════════════════════════════════════════

void RedisConnection::PostCommand(std::vector<std::string> argv,
                                   std::function<void(RedisValue)> on_reply)
{
    // trace 上下文跨线程传播：在调用线程捕获 trace_id，回调执行时还原
    if (on_reply)
        on_reply = gb::trace::WrapCallback(std::move(on_reply));

    // 所有 hiredis/连接状态操作都必须在所属 io_context 线程执行。
    // 调用方可能来自任意 Worker 线程，这里统一投递并携带生命周期令牌。
    uint64_t id   = next_cmd_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto     life = life_;
    Asio::post(io_ctx_, [this, life, id, argv = std::move(argv),
                         on_reply = std::move(on_reply)]() mutable {
        if (!life || !life->alive.load())
            return;
        PostCommandOnIo(id, std::move(argv), std::move(on_reply));
    });
}

void RedisConnection::PostCommandOnIo(uint64_t id,
                                      std::vector<std::string> argv,
                                      std::function<void(RedisValue)> on_reply)
{
    // 注意：连接握手链（OnConnectStep）在 connected_ 置位前就会调用本函数，
    // 因此这里不能检查 connected_ —— 断开后 async_ctx_ 为空，足以拒绝命令。
    if (!async_ctx_ || !ctx_alive_.load())
    {
        if (on_reply)
            on_reply(RedisValue::MakeError("not connected"));
        return;
    }

    pending_cbs_[id] = std::move(on_reply);

    std::vector<const char*> cargv;
    std::vector<size_t>      argvlen;
    cargv.reserve(argv.size());
    argvlen.reserve(argv.size());
    for (const auto& arg : argv)
    {
        cargv.push_back(arg.c_str());
        argvlen.push_back(arg.size());
    }

    int rc = redisAsyncCommandArgv(async_ctx_,
                                      CommandCallback,
                                      reinterpret_cast<void*>(static_cast<uintptr_t>(id)),
                                      static_cast<int>(cargv.size()),
                                      cargv.data(),
                                      argvlen.data());
    if (rc != REDIS_OK)
    {
        std::string err = async_ctx_ ? async_ctx_->errstr : "unknown redis error";
        gb::log::Error(std::source_location::current(), "redisAsyncCommandArgv failed: {}", err);
        auto it = pending_cbs_.find(id);
        if (it != pending_cbs_.end())
        {
            auto cb = std::move(it->second);
            pending_cbs_.erase(it);
            if (cb)
                cb(RedisValue::MakeError(err));
        }
    }
}

void RedisConnection::CommandCallback(redisAsyncContext* ac, void* r, void* privdata)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (!self)
        return;

    const uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(privdata));
    auto it = self->pending_cbs_.find(id);
    if (it == self->pending_cbs_.end())
        return;
    auto cb = std::move(it->second);
    self->pending_cbs_.erase(it);
    if (!cb)
        return;

    if (!r)
    {
        cb(RedisValue::MakeError("connection closed"));
        return;
    }

    auto* reply = static_cast<redisReply*>(r);
    cb(RedisValue::FromReply(reply));
}

void RedisConnection::StartConnectChain(const std::shared_ptr<ConnectChain>& chain)
{
    async_ctx_ = redisAsyncConnect(config_.host.c_str(), config_.port);
    if (!async_ctx_ || async_ctx_->err)
    {
        gb::log::Error(std::source_location::current(), "Redis async connect failed: {}",
                  async_ctx_ ? async_ctx_->errstr : "unknown error");
        if (async_ctx_)
        {
            redisAsyncFree(async_ctx_);
            async_ctx_ = nullptr;
        }
        CompleteConnectChain(chain, false);
        return;
    }

    async_ctx_->data = this;
    redisAsyncSetConnectCallback(async_ctx_, EvConnect);
    redisAsyncSetDisconnectCallback(async_ctx_, EvDisconnect);

    async_ctx_->ev.addRead  = EvAddRead;
    async_ctx_->ev.delRead  = EvDelRead;
    async_ctx_->ev.addWrite = EvAddWrite;
    async_ctx_->ev.delWrite = EvDelWrite;
    async_ctx_->ev.cleanup  = EvCleanup;
    async_ctx_->ev.data     = this;

    int fd = async_ctx_->c.fd;
    if (fd < 0)
    {
        gb::log::Error(std::source_location::current(), "Redis async get fd failed");
        redisAsyncFree(async_ctx_);
        async_ctx_ = nullptr;
        CompleteConnectChain(chain, false);
        return;
    }

    ctx_alive_.store(true);
    ++io_epoch_;
    // 注意：同一 fd 只能 assign 给一个 asio socket 对象——Windows 上对同一
    // 非 OVERLAPPED socket 第二次 CreateIoCompletionPort 会返回
    // ERROR_INVALID_PARAMETER，asio 的 assign() 会抛异常（历史死锁/崩溃根因）。
    // 因此 read/write 等待共用 descriptor_，用请求标志做电平触发式重武装。
    RedisAssignHandle(descriptor_, fd);
    OnAddRead();
    // 必须注册写事件：非阻塞 connect() 的完成通过"可写"事件通知，
    // hiredis 在 redisAsyncHandleWrite 内检测 connect 结果并触发 EvConnect。
    // 此前只注册了读事件，connect 永远不会完成 → Connect() 必然超时返回 false。
    OnAddWrite();
}

void RedisConnection::FailConnect()
{
    auto life = life_;
    Asio::post(io_ctx_, [this, life]() {
        if (!life->alive.load())
            return;
        if (connect_state_)
        {
            auto chain = connect_state_;
            CompleteConnectChain(chain, false, false);
        }
        if (async_ctx_)
        {
            auto* ac   = async_ctx_;
            async_ctx_ = nullptr;
            ctx_alive_.store(false);
            if (descriptor_.is_open())
                ac->c.fd = REDIS_INVALID_FD;
            redisAsyncFree(ac);
            Asio::error_code ec;
            descriptor_.close(ec);
        }
        else
        {
            ctx_alive_.store(false);
        }
        connect_state_.reset();
        auto cbs = std::move(pending_cbs_);
        pending_cbs_.clear();
        for (auto& kv : cbs)
        {
            if (kv.second)
                kv.second(RedisValue::MakeError("connection failed"));
        }
        // 同步 Connect 超时路径下 chain->done 已被置位，CompleteConnectChain 不会再次调度
        MaybeScheduleReconnectOnIo();
    });
}

void RedisConnection::DisconnectInternal()
{
    SetConnectedState(false);
    ctx_alive_.store(false);
    ++io_epoch_;

    auto* ac   = async_ctx_;
    async_ctx_ = nullptr;
    if (ac)
    {
        // socket 句柄由 descriptor_（asio）统一关闭；先置无效，避免 hiredis
        // redisFree→redisNetClose 与 asio 双重 closesocket（句柄可能已被复用）。
        if (descriptor_.is_open())
            ac->c.fd = REDIS_INVALID_FD;
        redisAsyncFree(ac);
    }

    read_requested_  = false;
    write_requested_ = false;
    // 复用本连接对象前必须复位 in_progress，否则旧等待已取消后标志卡死，
    // 重连时 OnAddRead/OnAddWrite 会因 in_progress_ 残留而不再武装。
    read_in_progress_  = false;
    write_in_progress_ = false;

    if (connect_state_)
    {
        auto chain = connect_state_;
        CompleteConnectChain(chain, false, false);
    }
    connect_state_.reset();

    // 兜底：hiredis 释放时未触发回调的挂起命令统一报错，避免调用方永久等待
    auto cbs = std::move(pending_cbs_);
    pending_cbs_.clear();
    for (auto& kv : cbs)
    {
        if (kv.second)
            kv.second(RedisValue::MakeError("connection closed"));
    }

    // 用 close() 而非 cancel()：close() 只做 reactor 反注册 + closesocket，
    // 不调用 CancelIoEx，不会触发 select_reactor 线程死锁（见 OnCleanupEv 注释）。
    Asio::error_code ec;
    descriptor_.close(ec);
}

// ── hiredis 事件回调（静态 thunk）──

void RedisConnection::EvAddRead(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnAddRead();
}

void RedisConnection::EvDelRead(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnDelRead();
}

void RedisConnection::EvAddWrite(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnAddWrite();
}

void RedisConnection::EvDelWrite(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnDelWrite();
}

void RedisConnection::EvCleanup(void* privdata)
{
    auto* self = static_cast<RedisConnection*>(privdata);
    if (self)
        self->OnCleanupEv();
}

void RedisConnection::EvConnect(const redisAsyncContext* ac, int status)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (self)
        self->OnConnectStatus(ac, status);
}

void RedisConnection::EvDisconnect(const redisAsyncContext* ac, int status)
{
    auto* self = static_cast<RedisConnection*>(ac->data);
    if (self)
        self->OnDisconnectStatus(ac, status);
}

// ── Asio IO 处理器 ──

void RedisConnection::OnAddRead()
{
    if (!async_ctx_ || !ctx_alive_)
        return;
    read_requested_ = true;
    if (read_in_progress_)
        return;
    read_in_progress_ = true;
    auto life  = life_;
    uint64_t epoch = io_epoch_;
    descriptor_.async_wait(RedisIoHandle::wait_read,
        [this, life, epoch](const Asio::error_code& ec) {
            if (!life || !life->alive.load())
                return;
            // 旧纪元（上一连接的 close 回调延迟到达）直接丢弃，否则会误杀新连接。
            if (epoch != io_epoch_)
                return;
            read_in_progress_ = false;
            // 断开/关闭后（close() 反注册触发 operation_aborted）async_ctx_ 已为空，
            // 必须直接返回，否则会向已释放的 hiredis 上下文读数据。
            if (!async_ctx_ || !ctx_alive_)
                return;
            // 等待阶段错误（如 Windows 非阻塞 connect 期间读等待返回 WSAENOTCONN）
            // 直接忽略：真正的对端断线/读写错误由 hiredis 在 handleRead/Write 内
            // 通过 errno/EOF 检测并触发 onDisconnect 回调。
            if (ec)
                return;
            redisAsyncHandleRead(async_ctx_);
            // 电平触发：仅当 hiredis 仍请求读且未被 handle 内 addRead 重新武装时补武装。
            // （hiredis 的 redisAsyncRead 每次处理完都会 addRead，这里只是兜底）
            if (read_requested_ && !read_in_progress_ && async_ctx_ && ctx_alive_)
                OnAddRead();
        });
}

void RedisConnection::OnDelRead()
{
    read_requested_ = false;
}

void RedisConnection::OnAddWrite()
{
    if (!async_ctx_ || !ctx_alive_)
        return;
    write_requested_ = true;
    if (write_in_progress_)
        return;
    write_in_progress_ = true;
    // 电平触发：socket 空闲时可写，等待触发后必须按 hiredis 的 addWrite/delWrite
    // 请求状态决定是否重新武装，否则会忙循环。
    auto life  = life_;
    uint64_t epoch = io_epoch_;
    descriptor_.async_wait(RedisIoHandle::wait_write,
        [this, life, epoch](const Asio::error_code& ec) {
            if (!life || !life->alive.load())
                return;
            if (epoch != io_epoch_)
                return;
            write_in_progress_ = false;
            // 断开/关闭后（close() 反注册触发 operation_aborted）async_ctx_ 已为空，
            // 必须直接返回，否则会向已释放的 hiredis 上下文写数据。
            if (!async_ctx_ || !ctx_alive_)
                return;
            if (ec)
                return;
            redisAsyncHandleWrite(async_ctx_);
            // 电平触发兜底：hiredis 在 redisAsyncHandleWrite 内部会自行
            // addWrite（未写完）/ delWrite（写完）。只有 hiredis 既没重新武装
            // 也没撤销时才补一次，避免无条件重武装导致的每命令多余写等待。
            if (write_requested_ && !write_in_progress_ && async_ctx_ && ctx_alive_)
                OnAddWrite();
        });
}

void RedisConnection::OnDelWrite()
{
    write_requested_ = false;
}

void RedisConnection::OnCleanupEv()
{
    // 绝不能在 hiredis 释放期间调用 descriptor_.cancel()：
    // cancel() 内部会调用 CancelIoEx(sock, 0)，而 select_reactor 线程正阻塞在
    // 本 socket 的同步 select() 上，CancelIoEx 无法取消该同步操作，会一直等待
    // → 实测死锁（OnCleanupEv called 之后永久卡住，IO 线程挂死，主线程 join 超时）。
    // 关闭统一由 DisconnectInternal 末尾的 descriptor_.close() 完成（无 CancelIoEx）。
    read_requested_  = false;
    write_requested_ = false;
}

void RedisConnection::OnSocketError(const char* reason)
{
    if (!async_ctx_ || !ctx_alive_.load())
        return;
    gb::log::Warn(std::source_location::current(), "[Redis] socket error ({}): {}:{}", reason, config_.host, config_.port);
    // 不能仅依赖 redisAsyncFree 触发 onDisconnect：连接尚未建立（REDIS_CONNECTED
    // 未置位）时 hiredis 不会回调 onDisconnect，async_ctx_ 会悬空。这里统一走
    // DisconnectInternal 完成清理/释放，再按配置调度自动重连。
    const bool reconnect = auto_reconnect_.load() && !manual_close_.load();
    DisconnectInternal();
    if (reconnect)
        MaybeScheduleReconnectOnIo();
}

void RedisConnection::OnConnectStatus(const redisAsyncContext* ac, int status)
{
    if (status != REDIS_OK)
    {
        gb::log::Error(std::source_location::current(), "Redis connect failed: {}", ac->errstr);

        // 首次建连失败时 hiredis 不会触发 onDisconnect：它在 onConnect 回调返回后由
        // __redisAsyncDisconnect 直接释放 ac。这里仍在 onConnect 回调内，不能调用
        // redisAsyncFree；也不能保留 async_ctx_ 悬空，否则下一次重连 TryReconnectOnIo
        // 会对已释放上下文再次 redisAsyncFree（Linux 实测 SIGSEGV）。先接管 fd 并在
        // 回调内清理本地状态，重连由 MaybeScheduleReconnectOnIo 统一调度。
        auto chain = connect_state_;
        connect_state_.reset();
        async_ctx_ = nullptr;
        ctx_alive_.store(false);
        ++io_epoch_;
        if (descriptor_.is_open())
            const_cast<redisAsyncContext*>(ac)->c.fd = REDIS_INVALID_FD;
        if (chain)
            CompleteConnectChain(chain, false, false);

        read_requested_  = false;
        write_requested_ = false;
        read_in_progress_  = false;
        write_in_progress_ = false;
        Asio::error_code ec;
        descriptor_.close(ec);

        auto cbs = std::move(pending_cbs_);
        pending_cbs_.clear();
        for (auto& kv : cbs)
        {
            if (kv.second)
                kv.second(RedisValue::MakeError("connection failed"));
        }
        MaybeScheduleReconnectOnIo();
        return;
    }

    gb::log::Info(std::source_location::current(), "Redis connected: {}:{}", config_.host, config_.port);

    if (connect_state_)
        OnConnectStep(connect_state_, RedisValue::MakeNil());
}

void RedisConnection::OnDisconnectStatus(const redisAsyncContext* ac, int status)
{
    // 主动 DisconnectInternal() 在 redisAsyncFree 前已置空 async_ctx_，
    // 此时 hiredis 释放回调里的 ac 与当前上下文不一致，直接忽略。
    if (ac != async_ctx_)
        return;

    gb::log::Warn(std::source_location::current(), "Redis disconnected: {}:{}", config_.host, config_.port);
    SetConnectedState(false);
    ctx_alive_.store(false);
    ++io_epoch_;

    // 统一由 descriptor_ 关闭底层句柄：先置无效，避免 hiredis 释放时二次 close。
    const_cast<redisAsyncContext*>(ac)->c.fd = REDIS_INVALID_FD;
    async_ctx_ = nullptr;
    read_requested_    = false;
    write_requested_   = false;
    read_in_progress_  = false;
    write_in_progress_ = false;
    {
        Asio::error_code ec;
        descriptor_.close(ec);
    }

    if (connect_state_)
    {
        auto chain = connect_state_;
        CompleteConnectChain(chain, false, false);
    }
    connect_state_.reset();

    // 断线时尚未收到回包的挂起命令统一报错，避免调用方永久等待
    auto cbs = std::move(pending_cbs_);
    pending_cbs_.clear();
    for (auto& kv : cbs)
    {
        if (kv.second)
            kv.second(RedisValue::MakeError("connection closed"));
    }

    MaybeScheduleReconnectOnIo();
}

void RedisConnection::OnConnectStep(const std::shared_ptr<ConnectChain>& chain,
                                     RedisValue v)
{
    if (chain->done.load())
        return;

    gb::log::Debug(std::source_location::current(), "[Redis] handshake step {}", chain->step);

    switch (chain->step)
    {
    case 0: // AUTH（配置了密码时）
        if (!config_.password.empty())
        {
            PostCommand({"AUTH", config_.password}, [chain, this](RedisValue r) {
                if (r.is_error())
                {
                    gb::log::Error(std::source_location::current(), "Redis AUTH failed: {}", r.err().message);
                    CompleteConnectChain(chain, false);
                    return;
                }
                chain->step = 1;
                OnConnectStep(chain, std::move(r));
            });
        }
        else
        {
            chain->step = 1;
            OnConnectStep(chain, std::move(v));
        }
        break;

    case 1: // 步骤 1：PING 探测
        PostCommand({"PING"}, [chain, this](RedisValue r) {
            if (r.is_error())
            {
                CompleteConnectChain(chain, false);
                return;
            }
            chain->step = 2;
            OnConnectStep(chain, std::move(r));
        });
        break;

    case 2: // HELLO 3（RESP3，失败回退 RESP2）
        PostCommand({"HELLO", "3"}, [chain, this](RedisValue r) {
            chain->step = 3;
            OnConnectStep(chain, std::move(r));
        });
        break;

    case 3:
        if (config_.db_index > 0)
        {
            PostCommand({"SELECT", std::to_string(config_.db_index)},
                        [chain, this](RedisValue r) {
                            if (r.is_error())
                            {
                                CompleteConnectChain(chain, false);
                                return;
                            }
                            CompleteConnectChain(chain, true);
                        });
        }
        else
        {
            CompleteConnectChain(chain, true);
        }
        break;

    default:
        CompleteConnectChain(chain, true);
        break;
    }
}
