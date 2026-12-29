#pragma once 
#include "define/def.h"
#include "define/define.h"
#include "network/asio_def.h"
#include <functional>
#include "script/script.h"
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>

namespace gb
{

template <typename F>
concept FUNC = requires () { std::is_function<F>::value; };

class IoWorker : public std::enable_shared_from_this<IoWorker>
{
	using ThreadPtr = std::unique_ptr<std::thread>;
	using ScriptPtr = std::shared_ptr<Script>;
public:
	IoWorker();
	virtual ~IoWorker();
public:
	void OnStart();
	void Run();
	void Stop();
	void GracefulStop();
	IoService& GetIoContext() { return m_ioContext_; }

public:
	uint32_t GetWorkerId();
	bool IsShuttingDown() const { return shutting_down_.load(); }

private:
	IoService			 m_ioContext_;
	IoServiceStrand		 m_ioContextStrand_;
	
	ThreadPtr    m_threadPtr_;
	std::atomic<bool> shutting_down_{false};
	bool              m_exited_{false};
	std::mutex        m_exit_mutex_;
	std::condition_variable m_exit_cv_;
    std::optional<Asio::executor_work_guard<IoService::executor_type>> work_guard_;
};

using IoWorkerPtr = std::shared_ptr<IoWorker>;

class IoServicePool 
{
public:
    IoServicePool(size_t workerNum = 4);

public:
	size_t GetWorkerCount() { return m_workers.size(); }
	IoWorkerPtr GetWorker(int index);
	IoWorkerPtr GetWorkerById(uint32_t id);
	std::pair<int,IoService&> GetIoService();
    const std::vector<IoWorkerPtr>&    Workers() const;
	void Stop();
	void GracefulStop();
    void Run();

public:
	

private:
	std::vector<IoWorkerPtr> m_workers;
	std::map<uint32_t, IoWorkerPtr> m_worker_map;			//key 线程id
    std::atomic<size_t> _next_service{0};
};


using IoServicePoolPtr = std::shared_ptr<IoServicePool>;
}
