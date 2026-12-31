module;
#include <google/protobuf/message.h>

#include <chrono>
#include <memory>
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
#include <unordered_map>
module gb.net.io;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.log.net;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{
Listener::Listener(IoService& io, IoServicePoolPtr& io_service_pool, const Endpoint& endpoint, TRANSPORT_TYPE transport_type)
	 : _io_service_pool(io_service_pool), _ios(io)
	 , _endpoint(endpoint)
	 , _transport_type(transport_type)
	// , _ios(io_service_pool->GetIoService().second)
	 , _acceptor(_ios)
	 , _retry_timer(_ios)
	 , _is_closed(false)
{
}
Listener::Listener(IoServicePoolPtr& io_service_pool, const Endpoint& endpoint, TRANSPORT_TYPE transport_type) 
	 : _io_service_pool(io_service_pool)
	 , _endpoint(endpoint)
	 , _transport_type(transport_type)
	 , _ios(io_service_pool->GetIoService().second)
	 , _acceptor(_ios)
	 , _retry_timer(_ios)
	 , _is_closed(false)
{
    gb::ResourceCounterInc<gb::resource_tag::Listener>();
}

//Listener(IoService& ios,IoServicePoolPtr& io_service_pool, const Endpoint& endpoint)
//     : _ios(ios)
//     , _io_service_pool(io_service_pool)
//	 , _endpoint(endpoint)
//	 , _acceptor(_ios)
//	 , _is_closed(false)
//{
//    RESOURCE_COUNTER_INC(Listener);
//}

 Listener::~Listener()
{
    gb::ResourceCounterDec<gb::resource_tag::Listener>();
}

void Listener::close()
{
	 std::lock_guard<std::mutex> _lock(_close_mutex);
    if (_is_closed.load()) return;
     _is_closed.store(true);

	 Error_code ec;
     _retry_timer.cancel();
     _acceptor.cancel(ec);
     _acceptor.close(ec);
	 
	 netlog::info("close(): listener closed: {}", EndpointToString(_endpoint));
}

bool Listener::is_close()
{
	std::lock_guard<std::mutex> _lock(_close_mutex);
    return _is_closed.load();
}

void Listener::set_create_callback(const callback_t& create_callback)
{
    _create_callback = create_callback;
}

void Listener::set_accept_callback(const callback_t& accept_callback)
{
    _accept_callback = accept_callback;
}

void Listener::set_accept_fail_callback(const fail_callback_t& accept_fail_callback)
{
    _accept_fail_callback = accept_fail_callback;
}

bool Listener::start_listen()
{
    Error_code ec;
    _acceptor.open(_endpoint.protocol(),ec);
    if (ec)
    {
        netlog::info("start_listen(): open acceptor failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }

    _acceptor.set_option(Acceptor::reuse_address(true), ec);
    if (ec)
    {
        netlog::info("start_listen(): set acceptor option failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }

    _acceptor.bind(_endpoint, ec);
    if (ec)
    {
        netlog::info("start_listen(): bind acceptor failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }

    _acceptor.listen(LISTEN_MAX_CONNECTIONS, ec);
    if (ec)
    {
        netlog::info("start_listen(): listen acceptor failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }
    
	netlog::info("start_listen(): listen succeed: {}", EndpointToString(_endpoint));

    _is_closed.store(false);
    async_accept();
    return true;
    
}

void Listener::async_accept()
{
    auto [io_service_index, ios] = _io_service_pool->GetIoService();
    SessionPtr session = std::make_shared<Session>(NET_TYPE::NT_SERVER, ios, Endpoint(), _transport_type);
    //session->SetIoServicePoolIndex(io_service_index);
    if (_create_callback)
        _create_callback(session);
    
    _acceptor.async_accept(session->socket(), std::bind(&Listener::on_accept, shared_from_this(), session, std::placeholders::_1));
}

void Listener::schedule_accept_retry(std::chrono::milliseconds delay)
{
    std::weak_ptr<Listener> weak_self = shared_from_this();
    _retry_timer.expires_after(delay);
    _retry_timer.async_wait([weak_self](const Error_code& error) {
        auto self = weak_self.lock();
        if (!self || error || self->_is_closed.load())
            return;
        self->async_accept();
    });
}

void Listener::on_accept(const SessionPtr& session, const Error_code& ec)
{
    if (_is_closed.load())
        return;

    if (ec)
    {
		netlog::info("on_accept(): accept error at: {} : {}", EndpointToString(_endpoint), ec.message());
        if (_accept_fail_callback)
        {
            NET_ErrorCode net_ec = ec == Asio::error::no_descriptors ? NET_ERROR_TOO_MANY_OPEN_FILES : NET_ERROR_UNKNOWN;
            _accept_fail_callback(net_ec, ec.message());
        }
        // 瞬时错误（如 fd 耗尽、连接被中断）不应关闭监听器：
        // 退避后继续 accept，避免一次失败导致服务永久停止接入
        if (!_is_closed.load())
            schedule_accept_retry(ec == Asio::error::no_descriptors ? std::chrono::milliseconds(500) : std::chrono::milliseconds(100));
    }
    else
    {
        session->update_remote_endpoint();
        if (session->is_ssl_socket())
        {
            auto ssl_sock = session->ssl_socket();
            if (ssl_sock)
            {
                std::weak_ptr<Listener> weak_self = shared_from_this();
                ssl_sock->async_handshake(Asio::ssl::stream_base::server, [weak_self, session](const Error_code& error) {
                    auto self = weak_self.lock();
                    if (!self)
                        return;
                    if (!error)
                    {
                        if (!session->is_closed() && self->_accept_callback)
                        {
                            self->_accept_callback(session);
                        }

                        if (!session->is_closed())
                        {
                            session->set_socket_connected();
                        }

                        if (!session->is_closed())
                            netlog::debug("on_accept(): accept connection at: {} : {}", EndpointToString(self->_endpoint), EndpointToString(session->remote_endpoint()));
                    }
                    else
                    {
                        netlog::error("handshake: {} : {} error:{}", EndpointToString(self->_endpoint), EndpointToString(session->remote_endpoint()), error.message());
                        // TLS 握手失败：显式关闭会话并释放该连接，不再让半开会话长期占用 fd。
                        if (session && !session->is_closed())
                            session->ShutDown();
                    }
                });
            }
            else
            {
                netlog::info("ssl::sock  not find ssl::socket point");
            }
        }
        else
        {

			if (!session->is_closed() && _accept_callback)
			{
				_accept_callback(session);
			}

			if (!session->is_closed())
			{
				session->set_socket_connected();
			}
			
			if (!session->is_closed())
				netlog::debug("on_accept(): accept connection at: {} : {}", EndpointToString(_endpoint),EndpointToString(session->remote_endpoint()));
        }
		async_accept();
    
    }

}

}
