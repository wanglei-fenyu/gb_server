module;
#include <source_location>
#include <google/protobuf/message.h>

#include <vector>
#include <exception>
#include <chrono>
#include <thread>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <condition_variable>
#include <optional>
#include <unordered_map>
module gb.net.io;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{
IoWorker::IoWorker(): m_ioContextStrand_(m_ioContext_)
{
}

 IoWorker::~IoWorker()
{
     Stop();
}

void IoWorker::OnStart()
{
}

void IoWorker::Run()
{
    work_guard_.emplace(Asio::make_work_guard(m_ioContext_));
	m_threadPtr_ = std::make_unique<std::thread>([this]() {
		OnStart();
		// io_context::run() 抛异常（业务回调/握手/反序列化等未捕获异常）不能逃出线程函数，
		// 否则会 std::terminate 整个进程；记录后继续运行剩余 handler（停止时正常退出）。
		for (;;)
		{
			try
			{
				m_ioContext_.run();
				break;
			}
			catch (const std::exception& e)
			{
				gb::log::Error(std::source_location::current(), "IoWorker unhandled exception in io handler: {}", e.what());
				if (m_ioContext_.stopped())
					break;
			}
			catch (...)
			{
				gb::log::Error(std::source_location::current(), "IoWorker unhandled unknown exception in io handler");
				if (m_ioContext_.stopped())
					break;
			}
		}
		{
			std::lock_guard<std::mutex> lk(m_exit_mutex_);
			m_exited_ = true;
		}
		m_exit_cv_.notify_all();
	});
}

void IoWorker::Stop()
{
    std::lock_guard<std::mutex> stop_lock(m_stop_mutex_);
    shutting_down_.store(true, std::memory_order_release);
    if (work_guard_)
        work_guard_->reset();
    m_ioContext_.stop();
    if (m_threadPtr_ && m_threadPtr_->joinable())
        m_threadPtr_->join();
}

void IoWorker::GracefulStop()
{
    std::lock_guard<std::mutex> stop_lock(m_stop_mutex_);
    bool expected = false;
    if (!shutting_down_.compare_exchange_strong(expected, true))
    {
        // 已在关闭流程中：等前一个调用完成 join 后直接返回
        return;
    }
    gb::log::Info(std::source_location::current(), "IoWorker {} entering graceful shutdown", GetWorkerId());
    if (work_guard_)
        work_guard_->reset();
    if (!m_threadPtr_ || !m_threadPtr_->joinable())
    {
        m_ioContext_.stop();
        return;
    }

    // 有界排干：释放 work_guard 后等待已入队 handler 自然执行完
    // （通过条件变量感知线程退出，不再向 io_context 挂定时器，因此不会让空载的 run() 空等超时）
    // 仅当仍有未取消的常驻工作导致超时，才强制 stop 兜底
    {
        std::unique_lock<std::mutex> lk(m_exit_mutex_);
        if (!m_exit_cv_.wait_for(lk, std::chrono::seconds(2), [this]() { return m_exited_; }))
        {
            gb::log::Warn(std::source_location::current(), "IoWorker {} graceful shutdown drain timeout, force stop", GetWorkerId());
            m_ioContext_.stop();
        }
    }
    m_threadPtr_->join();
    gb::log::Info(std::source_location::current(), "IoWorker {} shutdown complete", GetWorkerId());
}

uint32_t IoWorker::GetWorkerId()
{
    if (!m_threadPtr_)
        return 0;
    // 用 std::hash 而非对 thread::id 做指针强转（后者是未定义行为且依赖实现布局）。
    return static_cast<uint32_t>(std::hash<std::thread::id>{}(m_threadPtr_->get_id()));
}



IoServicePool::IoServicePool(size_t workerNum) :
    _next_service(0)
{
    for (size_t i = 0; i < workerNum; i++)
    {
        auto worker = IoWorkerPtr(new IoWorker());
        m_workers.push_back(worker);
    }
}

void IoServicePool::Stop()
{
    for (auto& worker : m_workers)
    {
        worker->Stop();
    }
}

void IoServicePool::GracefulStop()
{
    gb::log::Info(std::source_location::current(), "IoServicePool graceful shutdown initiated");
    for (auto& worker : m_workers)
    {
        worker->GracefulStop();
    }
    gb::log::Info(std::source_location::current(), "IoServicePool graceful shutdown complete");
}


IoWorkerPtr IoServicePool::GetWorker(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= m_workers.size())
        return nullptr;
    return m_workers.at(index);
}

IoWorkerPtr IoServicePool::GetWorkerById(uint32_t id)
{
    auto worker_it = m_worker_map.find(id);
    if (worker_it == m_worker_map.end())
        return nullptr;
    return worker_it->second;
}

std::pair<int, IoService&> IoServicePool::GetIoService()
{
    // 使用原子 fetch_add 实现无锁轮询，避免数据竞争
    size_t index = _next_service.fetch_add(1, std::memory_order_relaxed) % m_workers.size();
    return {static_cast<int>(index), m_workers[index]->GetIoContext()};
}

const std::vector<IoWorkerPtr>& IoServicePool::Workers() const
{
    return m_workers;
}

void IoServicePool::Run()
{
    for (const IoWorkerPtr e : m_workers)
    {
        e->Run();
        uint32_t id = e->GetWorkerId();
        m_worker_map.insert({id, e});
    }
}


} // 鍛藉悕绌洪棿 gb
