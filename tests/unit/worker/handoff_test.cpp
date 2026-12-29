#include <functional>
#include <memory>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <async_simple/coro/Lazy.h>
#include <async_simple/coro/SyncAwait.h>
#include <catch2/catch_test_macros.hpp>

import gb.base.handoff;

// ============================================================================
// tests/unit/worker/handoff_test.cpp — 协程挂起/恢复握手与回调桥接单元测试
// 覆盖：
//   - Handoff 单原子状态机的两种先后顺序与重复完成；
//   - 多线程并发交错下「挂起」与「负责恢复」恰好由同一方裁决；
//   - CallbackAwaiter 同步完成、poster 回投恢复线程、poster 失败内联降级。
// ============================================================================

using namespace gb;

namespace
{
/// 极简「Worker 线程」：单线程队列，用于验证协程恢复确实被投递回发起线程。
class FakeWorkerLoop
{
public:
    FakeWorkerLoop()
    {
        th_ = std::thread([this]() {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                tid_ = std::this_thread::get_id();
            }
            cv_.notify_all();
            for (;;)
            {
                std::function<void()> fn;
                {
                    std::unique_lock<std::mutex> lk(mtx_);
                    cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                    if (stop_ && queue_.empty())
                        return;
                    fn = std::move(queue_.front());
                    queue_.pop_front();
                }
                if (fn)
                    fn();
            }
        });
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait(lk, [this]() { return tid_ != std::thread::id{}; });
    }

    ~FakeWorkerLoop()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable())
            th_.join();
    }

    bool Post(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_)
                return false;
            queue_.push_back(std::move(fn));
        }
        cv_.notify_one();
        return true;
    }

    std::thread::id Tid() const { return tid_; }

private:
    std::mutex                        mtx_;
    std::condition_variable           cv_;
    std::deque<std::function<void()>> queue_;
    std::thread::id                   tid_{};
    std::thread                       th_;
    bool                              stop_{false};
};

/// 安装全局 CoroRuntimeHooks，析构时清空。
class HookGuard
{
public:
    explicit HookGuard(CoroResumePoster poster)
    {
        CoroRuntimeHooks hooks;
        hooks.current_poster = [poster = std::move(poster)]() -> CoroResumePoster {
            return poster;
        };
        SetCoroRuntimeHooks(std::move(hooks));
    }

    ~HookGuard() { SetCoroRuntimeHooks(CoroRuntimeHooks{}); }
};

} // namespace

// ============================================================================
// Handoff 状态机
// ============================================================================

TEST_CASE("handoff: 先完成再挂起 —— 不挂起且不会二次恢复", "[unit][handoff]")
{
    Handoff h;
    REQUIRE_FALSE(h.TryComplete()); // 消费者尚未挂起：由消费者自己看到已完成
    REQUIRE_FALSE(h.TrySuspend());  // 看到已完成 → await_suspend 返回 false
    REQUIRE(h.Completed());
    REQUIRE_FALSE(h.TryComplete()); // 重复完成
}

TEST_CASE("handoff: 先挂起再完成 —— 由生产者唯一负责恢复", "[unit][handoff]")
{
    Handoff h;
    REQUIRE(h.TrySuspend());
    REQUIRE(h.Completed() == false);
    REQUIRE(h.TryComplete());       // 挂起成功，由本次唯一负责 resume
    REQUIRE(h.Completed());
    REQUIRE_FALSE(h.TryComplete()); // 重复完成不会二次恢复
    REQUIRE_FALSE(h.TrySuspend());  // 挂起后再尝试挂起失败
}

TEST_CASE("handoff: 并发交错下挂起权与恢复权恰好归同一方", "[unit][handoff]")
{
    constexpr int kRounds = 10000;
    for (int i = 0; i < kRounds; ++i)
    {
        Handoff           h;
        std::atomic<int>  ready{0};
        std::atomic<bool> suspended{false};
        std::atomic<bool> need_resume{false};

        auto wait_both = [&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2)
                std::this_thread::yield();
        };

        std::thread producer([&]() {
            wait_both();
            need_resume.store(h.TryComplete(), std::memory_order_release);
        });
        wait_both();
        suspended.store(h.TrySuspend(), std::memory_order_release);
        producer.join();

        // 消费者挂起 ⇔ 生产者负责恢复：不可能出现「已挂起却没人恢复」或「未挂起却被恢复」
        REQUIRE(suspended.load() == need_resume.load());
    }
}

// ============================================================================
// CallbackAwaiter
// ============================================================================

namespace
{
async_simple::coro::Lazy<int> AwaitSyncValue()
{
    co_return co_await CallbackAwaiter<int>(
        [](std::function<void(int)> done) { done(11); });
}
} // namespace

TEST_CASE("handoff: CallbackAwaiter 同步完成直接返回", "[unit][handoff]")
{
    REQUIRE(async_simple::coro::syncAwait(AwaitSyncValue()) == 11);
}

TEST_CASE("handoff: CallbackAwaiter 经 poster 回投到发起线程恢复", "[unit][handoff]")
{
    FakeWorkerLoop loop;
    std::thread::id resumed_on{};
    std::thread::id completer_tid{};
    const std::thread::id caller_tid = std::this_thread::get_id();

    {
        HookGuard guard([&loop](std::function<void()> fn) { return loop.Post(std::move(fn)); });

        auto lazy = [&]() -> async_simple::coro::Lazy<int> {
            int v = co_await CallbackAwaiter<int>([&](std::function<void(int)> done) {
                std::thread([&completer_tid, done = std::move(done)]() mutable {
                    completer_tid = std::this_thread::get_id();
                    done(33);
                }).detach();
            });
            // 恢复后所在线程：应被 poster 投递到 FakeWorkerLoop 线程，而非完成回调线程
            resumed_on = std::this_thread::get_id();
            co_return v;
        };

        REQUIRE(async_simple::coro::syncAwait(lazy()) == 33);
    }

    REQUIRE(completer_tid != loop.Tid());
    REQUIRE(resumed_on == loop.Tid());
    REQUIRE(resumed_on != caller_tid);
}

TEST_CASE("handoff: CallbackAwaiter poster 投递失败时内联降级并只恢复一次", "[unit][handoff]")
{
    std::atomic<int> resumed{0};
    {
        HookGuard guard([](std::function<void()> fn) {
            (void)fn;
            return false; // 模拟 Worker 已关停 / 队列过载
        });

        auto make_coro = [&]() -> async_simple::coro::Lazy<int> {
            int v = co_await CallbackAwaiter<int>([](std::function<void(int)> done) {
                std::thread([done = std::move(done)]() mutable {
                    done(44);
                }).detach();
            });
            resumed.fetch_add(1, std::memory_order_acq_rel);
            co_return v;
        };

        REQUIRE(async_simple::coro::syncAwait(make_coro()) == 44);
    }
    REQUIRE(resumed.load() == 1);
}

TEST_CASE("handoff: CallbackAwaiter<void> 同步完成", "[unit][handoff]")
{
    auto make_coro = []() -> async_simple::coro::Lazy<int> {
        co_await CallbackAwaiter<void>([](std::function<void()> done) { done(); });
        co_return 1;
    };
    REQUIRE(async_simple::coro::syncAwait(make_coro()) == 1);
}
