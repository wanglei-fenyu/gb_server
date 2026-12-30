module;

#include <mutex>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <unordered_map>
module gb.server.scene.core;
import gb.net.io;
import gb.runtime.worker;
namespace gb
{

SliceWorkerTable& SliceWorkerTable::Instance()
{
    static SliceWorkerTable table;
    return table;
}

void SliceWorkerTable::Init(size_t worker_count)
{
    std::lock_guard<std::mutex> lock(mutex_);
    worker_count_ = worker_count > kMaxShardWorkers ? kMaxShardWorkers : worker_count;
    routes_.clear();
}

size_t SliceWorkerTable::WorkerCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return worker_count_;
}

uint32_t SliceWorkerTable::Pick(uint64_t slice_id, size_t worker_count)
{
    if (worker_count == 0)
        return 0;
    return static_cast<uint32_t>(ShardWorkerIndex(slice_id, worker_count));
}

uint32_t SliceWorkerTable::Resolve(uint64_t slice_id)
{
    if (slice_id == 0)
        return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_count_ == 0)
        return 0;
    const auto it = routes_.find(slice_id);
    if (it != routes_.end() && it->second >= 1 &&
        static_cast<size_t>(it->second) <= worker_count_)
        return it->second;

    const uint32_t picked = Pick(slice_id, worker_count_);
    if (picked != 0)
        routes_[slice_id] = picked;
    return picked;
}

uint32_t SliceWorkerTable::Lookup(uint64_t slice_id) const
{
    if (slice_id == 0)
        return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = routes_.find(slice_id);
    return it == routes_.end() ? 0 : it->second;
}

bool SliceWorkerTable::Rebind(uint64_t slice_id, uint32_t worker_index)
{
    if (slice_id == 0)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_index == 0 || static_cast<size_t>(worker_index) > worker_count_)
        return false;
    routes_[slice_id] = worker_index;
    return true;
}

bool SliceWorkerTable::Release(uint64_t slice_id)
{
    if (slice_id == 0)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return routes_.erase(slice_id) != 0;
}

size_t SliceWorkerTable::Size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return routes_.size();
}

void SliceWorkerTable::Clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    routes_.clear();
}

} // namespace gb
