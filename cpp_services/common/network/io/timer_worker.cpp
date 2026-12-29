module;
#include <google/protobuf/message.h>

#include <chrono>
#include <mutex>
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
     stop();
 }

bool TimerWorker::is_runing()
 {
    return _is_runing;
 }

 void TimerWorker::set_time_duration(const duration_t& time_duration)
{
    _time_duration = time_duration;
}

void TimerWorker::set_work_routine(const WorkRoutine& work_routine)
{
    _work_routine = work_routine;
}

void TimerWorker::start()
{
	if(_is_runing)
		return;
	_is_runing = true;

	std::lock_guard<std::mutex> _lock(_timer_mutex);
    _timer.expires_after(std::chrono::duration_cast<std::chrono::microseconds>(_time_duration));
    _timer.async_wait(Asio::bind_executor(_strand, std::bind(&TimerWorker::on_timeout, shared_from_this(), std::placeholders::_1)));

}

void TimerWorker::stop()
{
    if (!_is_runing)
        return;
    _is_runing = false;
    std::lock_guard<std::mutex> _lock(_timer_mutex);
    _timer.cancel();
}

void TimerWorker::on_timeout(const Error_code& ec)
{
    if (_is_runing)
    {
        time_point_t now = std::chrono::steady_clock::now();
        if (ec != Asio::error::operation_aborted && _work_routine)
        {
            _work_routine(now);
        }
        std::lock_guard<std::mutex> _lock(_timer_mutex);
		//auto duration_since_epoch = std::chrono::duration_cast<std::chrono::microseconds>(_time_duration);
        _timer.expires_at(_timer.expiry() + std::chrono::duration_cast<std::chrono::microseconds>(_time_duration));
		_timer.async_wait(Asio::bind_executor(_strand, std::bind(&TimerWorker::on_timeout, shared_from_this(), std::placeholders::_1)));
    }
}

}
