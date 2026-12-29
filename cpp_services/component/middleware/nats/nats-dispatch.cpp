module;

#include <exception>
#include <source_location>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
#include <nats/nats.h>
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
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.base.timer;
import gb.base.trace;
import gb.net.io;
namespace gb {void NatsShardHandlerTable::RegisterType(size_t   worker_index,
                                         uint32_t message_type,
                                         NatsHandler handler)
{
    if (worker_index >= NatsMaxWorkerSlots || !handler)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = slots_[worker_index];
    slot.by_type[message_type] =
        std::make_shared<NatsHandler>(std::move(handler));
    if (!slot.entry)
    {
        slot.entry = std::make_shared<NatsHandler>(
            [this, worker_index](const Meta& meta,
                                 const std::vector<uint8_t>& body,
                                 const std::string& reply_to) {
                Dispatch(worker_index, meta, body, reply_to);
            });
    }
}

void NatsShardHandlerTable::RegisterDefault(size_t worker_index, NatsHandler handler)
{
    if (worker_index >= NatsMaxWorkerSlots || !handler)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = slots_[worker_index];
    slot.default_handler = std::make_shared<NatsHandler>(std::move(handler));
    if (!slot.entry)
    {
        slot.entry = std::make_shared<NatsHandler>(
            [this, worker_index](const Meta& meta,
                                 const std::vector<uint8_t>& body,
                                 const std::string& reply_to) {
                Dispatch(worker_index, meta, body, reply_to);
            });
    }
}

NatsShardHandlerTable::HandlerPtr NatsShardHandlerTable::Entry(size_t worker_index) const
{
    if (worker_index >= NatsMaxWorkerSlots)
        return {};
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_[worker_index].entry;
}

size_t NatsShardHandlerTable::EntryCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const auto& slot : slots_)
        if (slot.entry) ++n;
    return n;
}

size_t NatsShardHandlerTable::TypeCount(size_t worker_index) const
{
    if (worker_index >= NatsMaxWorkerSlots)
        return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_[worker_index].by_type.size();
}

void NatsShardHandlerTable::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& slot : slots_)
    {
        slot.by_type.clear();
        slot.default_handler.reset();
        slot.entry.reset();
    }
}

bool NatsShardHandlerTable::Dispatch(size_t worker_index, const Meta& meta,
                                     const std::vector<uint8_t>& body,
                                     const std::string& reply_to) const
{
    // 回复属于请求-回复链路，由 inbox 直接唤醒发起方，不参与业务消息分发。
    if (meta.mode == MsgMode::Response)
    {
        gb::metrics::Metrics::Instance().Nats().OnShardDispatchSkipped("response");
        return false;
    }
    if (worker_index >= NatsMaxWorkerSlots)
        return false;

    HandlerPtr handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto& slot = slots_[worker_index];
        auto it = slot.by_type.find(meta.type);
        if (it != slot.by_type.end())
            handler = it->second;
        else if (slot.default_handler)
            handler = slot.default_handler;
        else
        {
            // 与 NetworkManager::LookupListen 同构：目标槽位没登记时回退全局槽位 0 的表，
            // 但消息仍在目标 Worker 线程执行（投递线程不变）。
            const auto& fallback = slots_[0];
            auto fit = fallback.by_type.find(meta.type);
            if (fit != fallback.by_type.end())
                handler = fit->second;
            else if (fallback.default_handler)
                handler = fallback.default_handler;
        }
    }

    if (!handler || !(*handler))
    {
        gb::metrics::Metrics::Instance().Nats().OnDropped("no_handler");
        gb::log::Debug(std::source_location::current(), "[NatsManager] no sharded handler for type {} on worker {}",
                  meta.type, worker_index);
        return false;
    }
    (*handler)(meta, body, reply_to);
    return true;
}

size_t ResolveShardWorkerIndex(const NatsWorkerIndexResolver& resolver,
                               uint32_t message_type,
                               uint64_t user_unique_id, size_t normal_worker_count)
{
    // 单测 / 单 Worker 进程没有分片概念：Router 里也不会注册 Normal Worker，
    // 直接固定主线程槽位（与 TCP 侧无 Worker 时的行为一致）。
    if (normal_worker_count == 0 || !resolver)
        return 0;
    return resolver(message_type, user_unique_id);
}

uint64_t CompleteShardPlayerId(const Meta& meta, const std::vector<uint8_t>& body,
                               const NatsShardKeyFn& key_of)
{
    if (meta.user_unique_id != 0)
        return meta.user_unique_id;
    if (!key_of)
        return 0;
    try
    {
        return key_of(meta, body);
    }
    catch (const std::exception& e)
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] sharded identity completion failed: {}", e.what());
        return 0;
    }
    catch (...)
    {
        gb::log::Warn(std::source_location::current(), "[NatsManager] sharded identity completion failed (unknown)");
        return 0;
    }
}

}
