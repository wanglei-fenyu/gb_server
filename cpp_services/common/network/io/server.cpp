module;
#include <google/protobuf/message.h>

#include <string>
#include <string_view>
#include <vector>
#include <chrono>
#include <memory>
#include <mutex>
#include <set>
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstring>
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
import gb.base.log.net;
import gb.base.metrics;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{

 ServerImpl::ServerImpl(const ServerOptions& options)
     : _options(options)
     , _is_runing(false)
     , _start_time(std::chrono::steady_clock::now())
     , _ticks_per_second(std::chrono::seconds(1).count())
     , _last_maintain_ticks(0)
     , _last_restart_listen_ticks(0)
     , _last_switch_stat_slot_ticks(0)
     , _last_print_connection_ticks(0)
{
    _slice_count = std::max(1, 1000 / MAINTAIN_INTERVAL_IN_MS);
    _slice_quota_in = _options.max_throughput_in == -1 ? -1 : std::max(0L, _options.max_throughput_in*1024L *1024L)/_slice_count;
    _slice_quota_out = _options.max_throughput_out == -1 ? -1 : std::max(0L, _options.max_throughput_out*1024L *1024L)/_slice_count;
    _max_pending_buffer_size = std::max(0L, _options.max_pending_buffer_size * 1024L * 1024L);
    _keep_alive_ticks        = _options.keep_alive_time == -1 ? -1 : std::max(1, _options.keep_alive_time) * _ticks_per_second;

    _restart_listen_interval_ticks = _ticks_per_second * 3;

    netlog::info("RpcServerImpl(): quota_in={}MB/s, quota_out={}MB/s, max_pending_buffer_size={}MB, keep_alive_time={}seconds",
                _slice_quota_in == -1 ? -1 : _slice_quota_in * _slice_count / (1024L * 1024L),
                _slice_quota_out == -1 ? -1 : _slice_quota_out * _slice_count / (1024L * 1024L),
                _max_pending_buffer_size / (1024L * 1024L),
                _keep_alive_ticks == -1 ? -1 : _keep_alive_ticks / _ticks_per_second);
}

 ServerImpl::~ServerImpl()
{
     Stop();
 }

bool ServerImpl::Start(std::string_view server_address)
{
    std::lock_guard<std::mutex> _lock(_start_stop_mutex);
    if (_is_runing)
        return false;
    _flow_controller.reset(new FlowController(_slice_quota_in == -1, _slice_quota_in,_slice_quota_out == -1, _slice_quota_out));
    
    _io_service_pool.reset(new IoServicePool(_options.io_service_pool_size));
    _io_service_pool->Run();

    _maintain_thread.reset(new IoWorker());
    _maintain_thread->Run();  //不加载脚本

    
    if (!ResolveAddress(_maintain_thread->GetIoContext(), std::string(server_address), &_listen_endpoint))
    {
        netlog::info("Start(): resolve server address failed: {}", server_address);
        _maintain_thread.reset();
        _io_service_pool.reset();
        _flow_controller.reset();
        return false;
    }

    if (_options.transport_type == TRANSPORT_TYPE::KCP)
    {
        _kcp_listener.reset(new KcpListener(_maintain_thread->GetIoContext(), _io_service_pool, _listen_endpoint));
        _kcp_listener->set_flow_controller(_flow_controller);
        _kcp_listener->set_create_callback(std::bind(&ServerImpl::OnCreated, shared_from_this(), std::placeholders::_1));
        _kcp_listener->set_accept_callback(std::bind(&ServerImpl::OnAccepted, shared_from_this(), std::placeholders::_1));
        _kcp_listener->set_accept_fail_callback(std::bind(&ServerImpl::OnAcceptedFailed, shared_from_this(), std::placeholders::_1, std::placeholders::_2));
        if (!_kcp_listener->start_listen())
        {
            netlog::info("Start(): kcp listen failed: {}", server_address);
            _kcp_listener.reset();
            _maintain_thread.reset();
            _io_service_pool.reset();
            _flow_controller.reset();
            return false;
        }
        netlog::info("Start(): kcp listen succeed: {}", server_address);
    }
    else
    {
        _listener.reset(new Listener(_maintain_thread->GetIoContext(), _io_service_pool, _listen_endpoint, _options.transport_type));
        _listener->set_create_callback(std::bind(&ServerImpl::OnCreated, shared_from_this(), std::placeholders::_1));
        _listener->set_accept_callback(std::bind(&ServerImpl::OnAccepted, shared_from_this(), std::placeholders::_1));
        _listener->set_accept_fail_callback(std::bind(&ServerImpl::OnAcceptedFailed, shared_from_this(), std::placeholders::_1, std::placeholders::_2));
        if (!_listener->start_listen())
        {
            netlog::info("Start(): listen failed: {}", server_address);
            _listener.reset();
            _maintain_thread.reset();
            _io_service_pool.reset();
            _flow_controller.reset();
            return false;
        }

        netlog::info("Start(): listen succeed:: {}", server_address);
    }
    _timer_worker.reset(new TimerWorker(_maintain_thread->GetIoContext()));
    _timer_worker->set_time_duration(std::chrono::milliseconds(MAINTAIN_INTERVAL_IN_MS));
    _timer_worker->set_work_routine(std::bind(&ServerImpl::TimerMaintain, shared_from_this(), std::placeholders::_1));
    _timer_worker->start();
    
    _is_runing = true;

    return true;
}

void ServerImpl::Stop()
{
    std::lock_guard<std::mutex> _lock(_start_stop_mutex);
    if (!_is_runing)
        return;
    _is_runing = false;
    if (_timer_worker)
        _timer_worker->stop();
    if (_listener)
        _listener->close();
    if (_kcp_listener)
        _kcp_listener->close();
    StopSession();
    if (_io_service_pool)
        _io_service_pool->GracefulStop();
    if (_maintain_thread)
        _maintain_thread->GracefulStop();

    _timer_worker.reset();
    _listener.reset();
    _kcp_listener.reset();
    ClearSession();
    // 注意：_io_service_pool / _maintain_thread 故意保留到 ServerImpl 析构再释放。
    // 子类（LoginApp/DbServer 的 HTTP、Redis、PG 等）持有其中 io_context 的引用，
    // 若在此处销毁会在清理阶段产生悬垂引用（已导致退出时卡死/崩溃）。
    _flow_controller.reset();
}

gb::time_point_t ServerImpl::GetStartTime()
{
    return _start_time;
}

gb::ServerOptions ServerImpl::GetOptions()
{
    return _options;
}

void ServerImpl::ResetOptions(const ServerOptions& options)
{
    int64_t old_slice_quota_in = _slice_quota_in;
    int64_t old_slice_quota_out = _slice_quota_out;
    int64_t old_max_pending_buffer_size = _max_pending_buffer_size;
    int64_t old_keep_alive_ticks = _keep_alive_ticks;
    int64_t old_max_connection_count = _options.max_connection_count;

	_options.max_throughput_in = options.max_throughput_in;
    _options.max_throughput_out = options.max_throughput_out;
    _options.max_pending_buffer_size = options.max_pending_buffer_size;
    _options.keep_alive_time = options.keep_alive_time;
    _options.max_connection_count = options.max_connection_count;


    _slice_quota_in = _options.max_throughput_in == -1 ? -1 : std::max(0L, _options.max_throughput_in * 1024L * 1024L) / _slice_count;
    _slice_quota_out = _options.max_throughput_out == -1 ? -1 : std::max(0L, _options.max_throughput_out * 1024L * 1024L) / _slice_count;
    _max_pending_buffer_size = std::max(0L, _options.max_pending_buffer_size * 1024L * 1024L);
    _keep_alive_ticks = _options.keep_alive_time == -1 ? -1 : std::max(1, _options.keep_alive_time) * _ticks_per_second;

    if (_max_pending_buffer_size != old_max_pending_buffer_size)
    {
        std::lock_guard<std::mutex> _lock(_session_set_mutex);
        for (const SessionPtr& e : _session_set)
        {
            e->set_max_pending_buffer_size(_max_pending_buffer_size);
        }
    }

    if (_slice_quota_in != old_slice_quota_in)
    {
        _flow_controller->reset_read_quota(_slice_quota_in == -1, _slice_quota_in);
    }

    if (_slice_quota_out != old_slice_quota_out)
    {
        _flow_controller->reset_write_quota(_slice_quota_out == -1, _slice_quota_out);
    }

    netlog::info("ResetOptions(): quota_in={}MB/s(old {}MB/s),\n quota_out={}MB/s(old {}MB/s),\n max_pending_buffer_size={}MB(old {}MB),\n keep_alive_time={}seconds(old {}seconds),\n max_connection_count={}(old {})",
         _slice_quota_in == -1 ? -1 : _slice_quota_in * _slice_count / (1024L * 1024L),
         old_slice_quota_in == -1 ? -1 : old_slice_quota_in * _slice_count / (1024L * 1024L),
         _slice_quota_out == -1 ? -1 : _slice_quota_out * _slice_count / (1024L * 1024L),
         old_slice_quota_out == -1 ? -1 : old_slice_quota_out * _slice_count / (1024L * 1024L),
         _max_pending_buffer_size / (1024L * 1024L),
         old_max_pending_buffer_size / (1024L * 1024L),
         _keep_alive_ticks == -1 ? -1 : _keep_alive_ticks / _ticks_per_second,
         old_keep_alive_ticks == -1 ? -1 : old_keep_alive_ticks / _ticks_per_second,
         _options.max_connection_count,
         old_max_connection_count);
}

int ServerImpl::ConnectionCount()
{
    std::lock_guard<std::mutex> _lock(_session_set_mutex);
    return _session_set.size();
}

void ServerImpl::GetPendingStat(int64_t* pending_message_count, int64_t* pending_buffer_size, int64_t* pending_data_size)
{
    std::lock_guard<std::mutex> _lock(_session_set_mutex);
    int64_t message_count = 0;
    int64_t buffer_size = 0;
    int64_t data_size = 0;
	for (const SessionPtr& e : _session_set)
    {
        message_count += e->pending_message_count();
        buffer_size += e->pending_buffer_size();
        data_size += e->pending_data_size();
    }
    *pending_message_count = message_count;
    *pending_buffer_size = buffer_size;
    *pending_data_size = data_size;
}

bool ServerImpl::IsListening()
{
    std::lock_guard<std::mutex> _lock(_start_stop_mutex);
    if (!_is_runing)
        return false;
    return _options.transport_type == TRANSPORT_TYPE::KCP ? !_kcp_listener->is_close() : !_listener->is_close();
}

bool ServerImpl::ReStartListen()
{
    std::lock_guard<std::mutex> _lock(_start_stop_mutex);
    if (!_is_runing.load())
        return false;
    return ReStartListenLocked();
}

bool ServerImpl::ReStartListenLocked()
{
    if (_options.transport_type == TRANSPORT_TYPE::KCP)
    {
        if (_kcp_listener)
            _kcp_listener->close();
        _kcp_listener.reset(new KcpListener(_io_service_pool, _listen_endpoint));
        _kcp_listener->set_flow_controller(_flow_controller);
        _kcp_listener->set_create_callback(std::bind(&ServerImpl::OnCreated, shared_from_this(), std::placeholders::_1));
        _kcp_listener->set_accept_callback(std::bind(&ServerImpl::OnAccepted, shared_from_this(), std::placeholders::_1));
        _kcp_listener->set_accept_fail_callback(std::bind(&ServerImpl::OnAcceptedFailed, shared_from_this(), std::placeholders::_1, std::placeholders::_2));
        if (!_kcp_listener->start_listen())
        {
            netlog::info("Start(): kcp listen failed");
            return false;
        }
        netlog::info("Start(): kcp listen succeed");
        return true;
    }

    if (_listener)
        _listener->close();
    _listener.reset(new Listener(_io_service_pool, _listen_endpoint, _options.transport_type));
    _listener->set_create_callback(std::bind(&ServerImpl::OnCreated, shared_from_this(), std::placeholders::_1));
    _listener->set_accept_callback(std::bind(&ServerImpl::OnAccepted, shared_from_this(), std::placeholders::_1));
    _listener->set_accept_fail_callback(std::bind(&ServerImpl::OnAcceptedFailed, shared_from_this(), std::placeholders::_1, std::placeholders::_2));
    if (!_listener->start_listen())
    {
        netlog::info("Start(): listen failed");
        return false;
    }
    netlog::info("Start(): listen succeed");
    return true;
}

gb::IoServicePoolPtr ServerImpl::GetIoServicePool()
{
    return _io_service_pool;
}

void ServerImpl::SetReceivedCallBack(Session::session_received_callback_t callback)
{
    _received_callback = callback;
}

void ServerImpl::SetConnnectCallBack(Session::session_connected_callback_t callback)
{
    _connected_callback = callback;
}

void ServerImpl::SetCloseCallBack(Session::session_closed_callback_t callback)
{
    _close_callback = callback;
}

void ServerImpl::OnCreated(const SessionPtr& session)
{
    session->set_flow_controller(_flow_controller);
    session->set_received_callback(std::bind(&ServerImpl::OnReceived, shared_from_this(), std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4));
    session->set_closed_callback(std::bind(&ServerImpl::OnClosed, shared_from_this(), std::placeholders::_1));

    if (_options.transport_type == TRANSPORT_TYPE::SSL)
    {
        session->set_ssl_server_file_path(_options.ssl_cert_file, _options.ssl_key_file);
    }
}

void ServerImpl::OnAccepted(const SessionPtr& session)
{
    if (!_is_runing)
    {
        session->close("server not runing");
        return;
    }
    
    size_t read_base_block_factor = std::min(_options.read_buffer_base_block_factor,(size_t)gb::kTranBufBlockMaxFactor);
    session->set_read_buffer_base_block_factor(read_base_block_factor);
    size_t write_base_block_factor = std::min(_options.write_buffer_base_block_factor,(size_t)gb::kTranBufBlockMaxFactor);
    session->set_write_buffer_base_block_factor(write_base_block_factor);

    session->set_no_delay(_options.no_delay);
    if (_options.max_connection_count != -1 && ConnectionCount() >= _options.max_connection_count)
    {
        session->close("exceed max connection count");
        return;
    }

    session->set_max_pending_buffer_size(_max_pending_buffer_size);
    session->reset_ticks(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - _start_time).count(), true);

    {
        std::lock_guard<std::mutex> _lock(_session_set_mutex);
        _session_set.insert(session);
        gb::metrics::Metrics::Instance().Connections().OnAccepted(_session_set.size());
    }

    if (_connected_callback)
        _connected_callback(session);

}

void ServerImpl::OnAcceptedFailed(NET_ErrorCode error_code, const std::string_view reason)
{
    netlog::info("OnAcceptedFailed(): code={}, reason={}", static_cast<int>(error_code), std::string(reason));
}

void ServerImpl::OnReceived(const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size)
{
    if (!_is_runing)
        return;

    gb::metrics::Metrics::Instance().Messages().OnReceived(meta_size, data_size);

    if (_received_callback)
        _received_callback(session, buffer, meta_size, data_size);
}

void ServerImpl::OnClosed(const SessionPtr& session)
{
	if (!_is_runing)
		return;

    if (_close_callback)
        _close_callback(session);

    std::lock_guard<std::mutex> _lock(_session_set_mutex);
    _session_set.erase(session);
    gb::metrics::Metrics::Instance().Connections().OnClosed(_session_set.size());
}

void ServerImpl::StopSession()
{
    std::lock_guard<std::mutex> _lock(_session_set_mutex);
    for (const auto& e : _session_set)
    {
        e->ShutDown();
    }
}

void ServerImpl::ClearSession()
{
    std::lock_guard<std::mutex> _lock(_session_set_mutex);
    _session_set.clear();
    gb::metrics::Metrics::Instance().Connections().OnCleared();
}

void ServerImpl::TimerMaintain(const time_point_t& now)
{
    int64_t now_ticks =  std::chrono::duration_cast<std::chrono::seconds>(now - _start_time).count();
    {
        // 使用 try_lock：Stop() 会持锁等待维护线程 join，若此处阻塞会形成死锁；
        // 拿不到锁说明正在启动/停止/重建监听，本轮跳过监听维护即可
        std::unique_lock<std::mutex> lock(_start_stop_mutex, std::try_to_lock);
        if (lock.owns_lock() && _is_runing.load())
        {
            bool listener_closed = _options.transport_type == TRANSPORT_TYPE::KCP
                ? (!_kcp_listener || _kcp_listener->is_close())
                : (!_listener || _listener->is_close());
            if (listener_closed && now_ticks - _last_restart_listen_ticks >= _restart_listen_interval_ticks)
            {
                _last_restart_listen_ticks = now_ticks;
                ReStartListenLocked();
            }
        }
    }

    if (_keep_alive_ticks != -1 || _slice_quota_in != -1 || _slice_quota_out != -1)
    {
        std::set<SessionPtr> sessions;
        {
			std::lock_guard<std::mutex> _lock(_session_set_mutex);
            sessions = _session_set;
        }
        if (_keep_alive_ticks != -1)
        {
            for (const SessionPtr& session : sessions)
            {
                if (session->is_closed())
                    continue;

                if (now_ticks - session->last_rw_ticks() >= _keep_alive_ticks)
                {
                    session->close("keep alive timeout");
                }
                else
                {
                    session->reset_ticks(now_ticks, false);
                }
            }
        }

        if (_slice_quota_in != -1)
        {
            _flow_controller->recharge_read_quota(_slice_quota_in);
            
            std::vector<FlowControlItem> trigger_list;
            trigger_list.reserve(sessions.size());

            for (const SessionPtr& session : sessions)
            {
                if (session->is_closed())
                    continue;

                int token = session->read_quota_token();
                if (token <= 0)
                {
                    trigger_list.push_back(FlowControlItem(token, session.get()));
                }
            }

            std::sort(trigger_list.begin(), trigger_list.end());
            for (const auto& item : trigger_list)
            {
                item.session->trigger_receive();
            }
        }

        if (_slice_quota_out != -1)
        {
            _flow_controller->recharge_write_quota(_slice_quota_out);
            std::vector<FlowControlItem> trigger_list;
            trigger_list.reserve(sessions.size());

            for (const SessionPtr& session : sessions)
            {
                if (session->is_closed())
                    continue;

                int token = session->write_quota_token();
                if (token <= 0)
                {
                    trigger_list.push_back(FlowControlItem(token, session.get()));
                }
            }

            std::sort(trigger_list.begin(), trigger_list.end());
            for (const auto& item : trigger_list)
            {
                item.session->trigger_send();
            }
        }
    }
    _last_maintain_ticks = now_ticks;
}



/**
 * -------------------------------------------------------------------------------------------------------------------------------------
 * -------------------------------------------------------------------------------------------------------------------------------------
 */


 Server::Server(const ServerOptions& option /*= ServerOptions()*/)
{
     _impl.reset(new ServerImpl(option));
 }

 Server::~Server()
{
     Stop();
 }

bool Server::Start(const std::string& server_address)
{
    return _impl->Start(server_address);
}

void Server::Stop()
{
    _impl->Stop();
}


gb::ServerOptions Server::GetOptions()
{
    return _impl->GetOptions();
}

void Server::ResetOptions(const ServerOptions& options)
{
    _impl->ResetOptions(options);
}

int Server::ConnectionCount()
{
    return _impl->ConnectionCount();
}

bool Server::IsListening()
{
    return _impl->IsListening();
}

const std::shared_ptr<gb::ServerImpl>& Server::impl()
{
    return _impl;
}

void Server::SetReceivedCallBack(Session::session_received_callback_t callback)
{
    _impl->SetReceivedCallBack(callback);
}

void Server::SetConnnectCallBack(Session::session_connected_callback_t callback)
{
    _impl->SetConnnectCallBack(callback);
}

void Server::SetCloseCallBack(Session::session_closed_callback_t callback)
{
    _impl->SetCloseCallBack(callback);
}

gb::IoServicePoolPtr Server::GetIoServicePool()
{
    return _impl->GetIoServicePool();
}

}
