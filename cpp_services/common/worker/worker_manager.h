#include "gb_base_prelude.h"
import gb.base.misc;

#pragma once
#include "worker.h"
#include "sharding.h"
#include <functional>
#include <limits>
#include <thread>
namespace gb
{
	class WorkerManager :public Singleton<WorkerManager>
	{
    public:
		WorkerManager();
		~WorkerManager();
        void InitMainWorker();
        WorkerPtr GetMainWorker() const;
        /// 创建 Normal Worker。
        /// @param worker_logic  工作逻辑
        /// @param service_type  业务类型（SWT_Normal / SWT_AI / SWT_Navigation 等）
        WorkerPtr CreateWorker(std::shared_ptr<IWorkerLogic> worker_logic,
                               ServiceWorkerType service_type = SWT_Normal);

        size_t Size() const;
        WorkerPtr GetWorker(size_t index) const;
        WorkerPtr GetCurWorker() const;
        /// 清掉当前线程的 Worker 上下文（测试套件隔离用：Lua 单测初始化 main worker
        /// 会把测试线程标记成 main worker，导致后续「无 Worker 回退 inline」用例误判）。
        void ClearCurrentWorker() const;

        /// 测试收尾：主动释放 main worker（及其 Lua state），避免进程静态析构期
        /// Lua 状态与全局单例的析构顺序不确定。仅用于测试进程退出前。
        void ShutdownMainWorker();
        /// 当前线程所属 Worker 的下标（主线程/未归属为 0），注册处理器/订阅时定位槽位。
        size_t    CurrentWorkerIndex() const;
        std::vector<std::thread>& GetThreads();
        std::vector<WorkerPtr>&   GetWorkers();
        bool                      PostToWorker(size_t index, const std::function<void()>& handler) const;
        bool                      PostToWorker(size_t index, std::function<void()>&& handler) const;
        bool                      PostToMain(const std::function<void()>& handler) const;
        bool                      PostToMain(std::function<void()>&& handler) const;
        bool                      IsMainThread() const;
        void                      BroadcastToWorkers(const std::function<void(const WorkerPtr&)>& dispatcher);

        /// 已创建的 Normal Worker 数量（不含 main worker）。
        size_t                    NormalWorkerCount() const;
        /// 按 key 的默认分片哈希计算归属的 Normal Worker 下标（1..N）。
        /// 与 Router::Stateless 默认 hash 规则一致（key % N）；没有 Normal Worker 返回 0。
        size_t                    ShardWorkerIndex(uint64_t key) const;

        /// 停止所有普通 worker 并等待线程退出（worker 线程内排干队列并执行 OnCleanup）。
        /// 主 worker 运行在主线程，不在此 join；可重复调用。
        void                      StopAndJoinWorkers();
    private:
        WorkerPtr                                     main_worker_;
        std::vector<WorkerPtr>                        workers;
        /// 已创建的 Normal Worker 数量（热路径只读，避免分片投递时加锁）
        std::atomic<size_t>                           normal_worker_count_{0};
        std::vector<std::thread>                      worker_threads;
        std::thread::id                               main_thread_id_;
        mutable std::mutex                            mutex_;
	};


}
