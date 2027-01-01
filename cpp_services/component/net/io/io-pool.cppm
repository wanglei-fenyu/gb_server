// ============================================================================
// gb.net.io : pool — IoWorker/IoServicePool/ProcessIoContext
// ============================================================================
module;
#include <thread>
#include <utility>
#include <vector>
#include <source_location>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstddef>
#include <cstdint>
#include <map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <memory>

export module gb.net.io : pool;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
import gb.base.proto_fwd;
export {
namespace gb
{

template <typename F>
concept FUNC = requires () { std::is_function<F>::value; };

class IoWorker : public std::enable_shared_from_this<IoWorker>
{
	using ThreadPtr = std::unique_ptr<std::thread>;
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
	std::mutex        m_stop_mutex_; // 串行化 Stop / GracefulStop，避免并发 join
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

namespace gb
{

class IoServicePool;

/// 进程级共享 IO 池注册表。
///
/// 服务器进程（ServerApp）在 Server::Start() 之后把整个 IO 池注册进来，
/// 中间件（Redis/PG）通过 TryGet() 轮询获取池中的 io_context
/// （每次调用返回下一个 worker 的上下文，操作分散到整个池，避免集中到单个线程）。
/// 非服务器进程（db_test 等）未注册时 TryGet() 返回 nullptr，
/// 中间件回退到自建 io_context + 后台线程。
///
/// 生命周期：池由 ServerImpl 持有，进程退出时随 server_ 析构（~ServerImpl → Stop()）。
/// 中间件在受控关闭阶段（CloseRedisPool/ClosePgConnection）使用它时池必然还活着，
/// 且此处以 shared_ptr 持有，进一步保证池对象不会提前销毁。
class ProcessIoContext
{
public:
    static void Set(const std::shared_ptr<IoServicePool>& pool);

    /// 清除注册（关闭阶段调用，释放对 IO 池的额外持有）
    static void Clear();

    /// 轮询获取池中一个 io_context；未注册时返回 nullptr。
    static Asio::io_context* TryGet();

    /// 是否已注册共享 IO 池（纯检查，不推进轮询）。
    static bool HasPool();

private:
    static std::shared_ptr<IoServicePool>& Storage();
};

} // namespace gb
} // export
