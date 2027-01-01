// ============================================================================
// gb.net.io : timer_worker — TimerWorker 定时回调线程
// ============================================================================
module;
#include <atomic>
#include <source_location>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <functional>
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
    /// 所有 _timer 操作只在 _strand 上执行（start/stop 通过 post 串行化）。
    void ArmOnStrand();
    void CancelOnStrand();

private:
    IoService& _io_service;
    duration_t  _time_duration;
    WorkRoutine _work_routine;
    /// 期望运行状态；由 strand 上的定时器回调读取，避免 stop 后继续重挂。
    std::atomic<bool>   _is_runing;
    Asio::steady_timer  _timer;
    IoServiceStrand     _strand;
};

using TimerWorkerPtr = std::shared_ptr<TimerWorker>;
}
} // export
