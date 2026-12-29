module;

#include <source_location>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <functional>
#include <utility>
#include <cstdint>
#include <stdexcept>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
module gb.middleware.etcd;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.net.base;
// Watch 监听：注册、前缀监听、取消与事件填充。

namespace gb {// ────────────────────────────────────────────────────────────────────────
// Watch（监听）
// ────────────────────────────────────────────────────────────────────────

int64_t EtcdManager::Watch(const std::string& key, bool recursive, EtcdWatchCallback cb)
{
    auto client = GetClient();
    if (!client)
    {
        gb::log::Warn(std::source_location::current(), "[EtcdManager] Watch while disconnected");
        return -1;
    }
    if (!cb)
    {
        gb::log::Warn(std::source_location::current(), "[EtcdManager] Watch: empty callback");
        return -1;
    }

    int64_t watch_id = next_watch_id_.fetch_add(1, std::memory_order_relaxed);
    if (watch_id <= 0)
        return -1;

    // 回调投递到发起 Watch 的 Worker（Lua 回调函数归属其 Lua 状态）；
    // 非 Worker 线程（如主线程直接调用）回退到 Main Worker。
    const auto& hooks  = GetEtcdRuntimeHooks();
    EtcdPoster  poster = hooks.current_poster ? hooks.current_poster() : EtcdPoster{};
    if (!poster && hooks.main_poster)
        poster = hooks.main_poster();
    if (!poster)
        poster = [](std::function<void()> fn) {
            if (fn)
                fn();
            return true;
        };
    auto ctx = std::make_shared<WatchCtx>();
    ctx->id  = watch_id;
    ctx->cb  = std::move(cb);

    auto watcher_cb = [this, watch_id, ctx, poster](etcd::Response resp) mutable {
        // 在 watcher 线程执行 —— 只负责回投，不触碰注册表
        poster([this, watch_id, ctx, resp = std::move(resp)]() mutable {
            // 主线程 Worker 帧循环内执行
            std::shared_ptr<WatchCtx> current;
            {
                std::lock_guard<std::mutex> lock(watch_mutex_);
                auto it = watches_.find(watch_id);
                if (it != watches_.end())
                    current = it->second;
            }
            if (!current)
                return;   // 已取消 / 已注销

            std::vector<EtcdWatchEvent> events;
            int ec = resp.is_ok() ? EtcdError::OK : MapError(resp.error_code());
            if (ec == EtcdError::OK)
                FillWatchEvent(resp, events);

            if (ec != EtcdError::OK)
            {
                // watch 结束/出错 —— 从注册表移除，回调通知
                std::lock_guard<std::mutex> lock(watch_mutex_);
                watches_.erase(watch_id);
                current->watcher.reset();
            }

            if (current->cb)
                current->cb(watch_id, ec, events);
        });
    };

    try
    {
        auto watcher = std::make_shared<etcd::Watcher>(*client, key, watcher_cb, recursive);
        ctx->watcher = watcher;
    }
    catch (const std::exception& e)
    {
        gb::log::Error(std::source_location::current(), "[EtcdManager] Watch create failed for '{}': {}", key, e.what());
        return -1;
    }

    {
        std::lock_guard<std::mutex> lock(watch_mutex_);
        watches_[watch_id] = ctx;
    }
    gb::log::Info(std::source_location::current(), "[EtcdManager] watch {} on '{}' (recursive={})", watch_id, key, recursive);
    return watch_id;
}

int64_t EtcdManager::WatchPrefix(const std::string& prefix, EtcdWatchCallback cb)
{
    return Watch(prefix, true, std::move(cb));
}

void EtcdManager::CancelWatch(int64_t watch_id)
{
    if (watch_id <= 0)
        return;

    std::shared_ptr<WatchCtx> ctx;
    {
        std::lock_guard<std::mutex> lock(watch_mutex_);
        auto it = watches_.find(watch_id);
        if (it == watches_.end())
            return;
        ctx = it->second;
        watches_.erase(it);
    }

    if (ctx->watcher)
    {
        ctx->watcher->Cancel();
        ctx->watcher.reset();
    }
    gb::log::Info(std::source_location::current(), "[EtcdManager] watch {} cancelled", watch_id);
}

void EtcdManager::FillWatchEvent(const etcd::Response& resp, std::vector<EtcdWatchEvent>& out)
{
    for (const auto& ev : resp.events())
    {
        EtcdWatchEvent e;
        switch (ev.event_type())
        {
        case etcd::Event::EventType::PUT:
            e.type = EtcdEventType::Put;
            break;
        case etcd::Event::EventType::DELETE_:
            e.type = EtcdEventType::Delete;
            break;
        default:
            e.type = EtcdEventType::Invalid;
            break;
        }
        if (ev.has_kv())
        {
            e.key   = ev.kv().key();
            e.value = ev.kv().as_string();
        }
        if (ev.has_prev_kv())
            e.prev_value = ev.prev_kv().as_string();
        out.push_back(std::move(e));
    }
}

}
