// ============================================================================
// gb.net.io : timer_worker — TimerWorker 定时回调线程
// ============================================================================
module;
#include <source_location>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <functional>
#include <mutex>
#include <memory>

export module gb.net.io : timer_worker;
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
class TimerWorker : public std::enable_shared_from_this<TimerWorker>
{
	using WorkRoutine = std::function<void (const time_point_t& /*当前时间*/)>;

public:
    TimerWorker(IoService& ios);
    ~TimerWorker();

    bool is_runing();

    void set_time_duration(const duration_t& time_duration);
    void set_work_routine(const WorkRoutine& work_routine);
    void start();
    void stop();

private:
    void on_timeout(const Error_code& ec);

private:
    IoService& _io_service;
    duration_t  _time_duration;
    WorkRoutine _work_routine;
    bool        _is_runing;
    Asio::steady_timer   _timer;
    std::mutex           _timer_mutex;
    IoServiceStrand      _strand;
};

using TimerWorkerPtr = std::shared_ptr<TimerWorker>;
}
} // export
