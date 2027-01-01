module;
#include <google/protobuf/message.h>

#include <source_location>
#include <chrono>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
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
#include <memory>
#include <unordered_map>
module gb.net.io;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{

 TimerWorker::TimerWorker(IoService& ios) 
	 : _io_service(ios)
	 , _is_runing(false)
	 , _time_duration(std::chrono::seconds(1).count())
	 , _work_routine(nullptr)
	 , _timer(_io_service)
	 , _strand(_io_service)
{
}

 TimerWorker::~TimerWorker()
 {
     // 析构时不能再通过 shared_from_this() 投递任务（已无其他持有者），直接停表。
     _is_runing.store(false, std::memory_order_release);
     try
     {
         _timer.cancel();
     }
     catch (...)
     {
     }
 }

bool TimerWorker::is_runing()
 {
    return _is_runing.load(std::memory_order_acquire);
 }

 void TimerWorker::set_time_duration(const duration_t& time_duration)
{
    // 约定：仅在 start() 之前配置，运行期不修改。
    _time_duration = time_duration;
}

void TimerWorker::set_work_routine(const WorkRoutine& work_routine)
{
    // 约定：仅在 start() 之前配置；定时回调在 strand 上读取。
    _work_routine = work_routine;
}

void TimerWorker::start()
{
    const bool was_running = _is_runing.exchange(true, std::memory_order_acq_rel);
    if (was_running)
        return;

    auto self = shared_from_this();
    Asio::post(_strand, [this, self]() { ArmOnStrand(); });
}

void TimerWorker::stop()
{
    const bool was_running = _is_runing.exchange(false, std::memory_order_acq_rel);
    if (!was_running)
        return;

    auto self = shared_from_this();
    Asio::post(_strand, [this, self]() { CancelOnStrand(); });
}

void TimerWorker::ArmOnStrand()
{
    // start/stop 与回调都在同一 strand 上串行执行，这里看到的状态即最终期望。
    if (!_is_runing.load(std::memory_order_acquire))
        return;

    _timer.expires_after(std::chrono::duration_cast<std::chrono::microseconds>(_time_duration));
    _timer.async_wait(Asio::bind_executor(
        _strand, std::bind(&TimerWorker::on_timeout, shared_from_this(), std::placeholders::_1)));
}

void TimerWorker::CancelOnStrand()
{
    try
    {
        _timer.cancel();
    }
    catch (...)
    {
    }
}

void TimerWorker::on_timeout(const Error_code& ec)
{
    if (!_is_runing.load(std::memory_order_acquire))
        return;
    if (ec == Asio::error::operation_aborted)
        return;

    time_point_t now = std::chrono::steady_clock::now();
    if (_work_routine)
    {
        try
        {
            _work_routine(now);
        }
        catch (const std::exception& e)
        {
            gb::log::Error(std::source_location::current(), "TimerWorker callback threw exception: {}", e.what());
        }
        catch (...)
        {
            gb::log::Error(std::source_location::current(), "TimerWorker callback threw unknown exception");
        }
    }

    // 回调执行期间可能已被 stop()：不再重挂，避免 stop 之后定时器继续跳动。
    if (!_is_runing.load(std::memory_order_acquire))
        return;

    _timer.expires_at(_timer.expiry() + std::chrono::duration_cast<std::chrono::microseconds>(_time_duration));
    _timer.async_wait(Asio::bind_executor(
        _strand, std::bind(&TimerWorker::on_timeout, shared_from_this(), std::placeholders::_1)));
}

} // namespace gb
