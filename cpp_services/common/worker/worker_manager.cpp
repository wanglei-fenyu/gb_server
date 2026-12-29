module;

#include <vector>
#include <thread>
#include <memory>
#include <mutex>
#include <functional>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <future>
#include <asio.hpp>
#include <asio/error.hpp>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <unordered_set>
#include <string>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
module gb.runtime.worker;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.timer;
import gb.script.core;
namespace gb
{

namespace
{
thread_local WorkerPtr tl_current_worker;

/// 背压恢复回调：Worker 队列从过载恢复健康时由装配层注入（恢复被暂停的连接）。
std::mutex         g_recovered_hook_mutex;
WorkerRecoveredHook g_recovered_hook;

void OnWorkerRecovered()
{
    WorkerRecoveredHook hook;
    {
        std::lock_guard<std::mutex> lock(g_recovered_hook_mutex);
        hook = g_recovered_hook;
    }
    if (hook)
        hook();
}
} // namespace

void SetWorkerRecoveredHook(WorkerRecoveredHook hook)
{
    std::lock_guard<std::mutex> lock(g_recovered_hook_mutex);
    g_recovered_hook = std::move(hook);
}

 WorkerManager::WorkerManager()
{
    main_thread_id_ = std::this_thread::get_id();
}

 WorkerManager::~WorkerManager()
{
    if (main_worker_)
        main_worker_->Stop();
    for (auto& worker : workers)
        worker->Stop();
    for (auto& thread : worker_threads)
        if (thread.joinable())
            thread.join();
}

void WorkerManager::InitMainWorker()
{
    if (main_worker_)
        return;
    main_worker_ = std::make_shared<Worker>(Worker::WorkerType::MAIN);
    uint32_t thread_id = static_cast<uint32_t>(std::hash<std::thread::id>{}(main_thread_id_));
    main_worker_->Init(thread_id, 0);
    main_worker_->SetRecoveredCallback(OnWorkerRecovered);
    tl_current_worker = main_worker_;
    main_worker_->OnStart();
}

WorkerPtr WorkerManager::GetMainWorker() const
{
    return main_worker_;
}

 WorkerPtr WorkerManager::CreateWorker(std::shared_ptr<IWorkerLogic> worker_logic, ServiceWorkerType service_type)
 {
	 WorkerPtr       work      = std::make_shared<Worker>(Worker::WorkerType::NORMAL);
	 work->SetWorkerLogic(worker_logic);
     work->SetServiceType(service_type);
     work->SetRecoveredCallback(OnWorkerRecovered);
     size_t index = 1;
     {
         std::lock_guard<std::mutex> lock(mutex_);
         index = workers.size() + 1;
         workers.push_back(work);
         normal_worker_count_.fetch_add(1, std::memory_order_release);
     }
     // 同步等待句柄：worker 线程完成 OnStart（runing_ = true）后 set_value，
     // 消除启动竞态——CreateWorker 返回后即可安全 Post，否则首条消息可能在
     // 线程执行 OnStart 前到达，被 EnqueueTask 以 !runing_ 拒绝丢弃
     auto ready  = std::make_shared<std::promise<void>>();
     auto future = ready->get_future();
     worker_threads.emplace_back([work, index, ready]() {
         std::thread::id id        = std::this_thread::get_id();
         uint32_t        thread_id = static_cast<uint32_t>(std::hash<std::thread::id>{}(id));
         work->Init(thread_id, index);
         tl_current_worker = work;
         work->OnStart();
         ready->set_value();
         work->Run();
         tl_current_worker.reset();
     });
     // 阻塞到 OnStart 完成（毫秒级，一次性启动开销）
     future.wait();
     return work;
 }

size_t WorkerManager::Size() const
{
    return workers.size() + (main_worker_ ? 1 : 0);
}

gb::WorkerPtr WorkerManager::GetWorker(size_t index) const
{
    if (index == 0)
        return main_worker_;
    if (index > workers.size())
        return nullptr;
    return workers[index - 1];
}

gb::WorkerPtr WorkerManager::GetCurWorker() const
{
    return tl_current_worker;
}

void WorkerManager::ClearCurrentWorker() const
{
    tl_current_worker.reset();
}

void WorkerManager::ShutdownMainWorker()
{
    std::lock_guard<std::mutex> lock(mutex_);
    main_worker_.reset();
}

std::vector<std::thread>& WorkerManager::GetThreads()
{
    return worker_threads;
}

std::vector<WorkerPtr>& WorkerManager::GetWorkers()
{
    return workers;
}

bool WorkerManager::PostToWorker(size_t index, const std::function<void()>& handler) const
{
    auto worker = GetWorker(index);
    if (!worker || !handler)
        return false;
    return worker->Post(handler);
}

bool WorkerManager::PostToWorker(size_t index, std::function<void()>&& handler) const
{
    auto worker = GetWorker(index);
    if (!worker || !handler)
        return false;
    return worker->Post(std::move(handler));
}

bool WorkerManager::PostToMain(const std::function<void()>& handler) const
{
    if (!main_worker_ || !handler)
        return false;
    return main_worker_->Post(handler);
}

bool WorkerManager::PostToMain(std::function<void()>&& handler) const
{
    if (!main_worker_ || !handler)
        return false;
    return main_worker_->Post(std::move(handler));
}

bool WorkerManager::IsMainThread() const
{
    return std::this_thread::get_id() == main_thread_id_;
}

void WorkerManager::StopAndJoinWorkers()
{
    for (auto& worker : workers)
    {
        if (worker)
            worker->Stop();
    }
    for (auto& thread : worker_threads)
    {
        if (thread.joinable())
            thread.join();
    }
    worker_threads.clear();
    if (main_worker_)
        main_worker_->Stop();
}

size_t WorkerManager::CurrentWorkerIndex() const
{
    auto cur = GetCurWorker();
    return cur ? static_cast<size_t>(cur->GetIndex()) : 0;
}

size_t WorkerManager::NormalWorkerCount() const
{
    return normal_worker_count_.load(std::memory_order_acquire);
}

size_t WorkerManager::ShardWorkerIndex(uint64_t key) const
{
    return gb::ShardWorkerIndex(key, NormalWorkerCount());
}

void WorkerManager::BroadcastToWorkers(const std::function<void(const WorkerPtr&)>& dispatcher)
{
    if (!dispatcher)
        return;
    std::vector<WorkerPtr> workers_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        workers_copy = workers;
    }
    for (auto& worker : workers_copy)
    {
        if (!worker)
            continue;
        WorkerWeakPtr weak_worker = worker;
        worker->Post([dispatcher, weak_worker]() {
            auto target = weak_worker.lock();
            if (target)
                dispatcher(target);
        });
    }
}

}
