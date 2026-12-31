module;

#include <exception>
#include <string>
#include <cstddef>
#include <stdexcept>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <atomic>
#include <memory>
#include <deque>
#include <chrono>
#include <vector>
#include <ikcp.h>
module gb.net.stream;
import gb.base.buffer;
import gb.base.define;
import gb.base.log.net;
import gb.net.base;
namespace gb
{

SslTransport::SslTransport(ByteStream* host, NET_TYPE net_type, IoService& ios)
    : _io_service(ios)
    , _net_type(net_type)
    , _ssl_context(net_type == NET_TYPE::NT_SERVER ? Asio::ssl::context::tlsv12_server : Asio::ssl::context::tlsv12_client)
    , _socket(ios, _ssl_context)
{
    _host = host;
    gb::ResourceCounterInc<gb::resource_tag::SslTransport>();
}

SslTransport::~SslTransport()
{
    Error_code ec;
    _socket.lowest_layer().close(ec);
    gb::ResourceCounterDec<gb::resource_tag::SslTransport>();
}

void SslTransport::async_connect(const Endpoint& remote_endpoint)
{
    auto host = _host->shared_from_this();
    _socket.lowest_layer().async_connect(remote_endpoint, [host, this](const Error_code& error) {
        on_connect(error);
    });
}

void SslTransport::on_connect(const Error_code& error)
{
    // 底层 TCP 连接失败时立即上报并关闭：不再对已失败的连接发 TLS 握手。
    if (error)
    {
        netlog::error("ssl connect error: {}", error.message());
        _host->close("connect failed:" + error.message());
        return;
    }
    auto host = _host->shared_from_this();
    _socket.async_handshake(Asio::ssl::stream_base::client, [host, this](const Error_code& hs_error) {
        on_handshake(hs_error);
    });
}

void SslTransport::on_handshake(const Error_code& error)
{
    if (!error)
    {
        if (!_host->is_connecting())
        {
            return;
        }
        _host->set_socket_connected();
    }
    else
    {
        netlog::error("handshake error: {}", error.message());
        _host->close("handshake failed:" + error.message());
    }
}

void SslTransport::close()
{
    Error_code ec;
    _socket.lowest_layer().shutdown(Socket::shutdown_both, ec);
}

bool SslTransport::set_connected_options(Endpoint& local_endpoint, bool no_delay)
{
    Error_code ec;
    _socket.lowest_layer().set_option(Asio::ip::tcp::no_delay(no_delay), ec);
    if (ec)
    {
        netlog::info("set no_delay option failed: {} ", ec.message().c_str());
        _host->close("set no_delay option failed: " + ec.message());
        return false;
    }

    local_endpoint = _socket.lowest_layer().local_endpoint(ec);
    if (ec)
    {
        netlog::info("get local endpoint failed: {} ", ec.message().c_str());
        _host->close("get local endpoint failed: " + ec.message());
        return false;
    }
    return true;
}

void SslTransport::async_read_some(char* data, size_t size)
{
    auto host = _host->shared_from_this();
    _socket.async_read_some(Asio::buffer(data, size), [host](const Error_code& error, std::size_t bytes_transferred) {
        host->on_read_some(error, bytes_transferred);
    });
}

void SslTransport::async_write_some(const char* data, size_t size)
{
    auto host = _host->shared_from_this();
    _socket.async_write_some(Asio::buffer(data, size), [host](const Error_code& error, std::size_t bytes_transferred) {
        host->on_write_some(error, bytes_transferred);
    });
}

Socket& SslTransport::socket()
{
    return _socket.next_layer();
}

SSLSocket* SslTransport::ssl_socket()
{
    return &_socket;
}

bool SslTransport::is_ssl() const
{
    return true;
}

void SslTransport::update_remote_endpoint(Endpoint& remote_endpoint)
{
    Error_code ec;
    remote_endpoint = _socket.lowest_layer().remote_endpoint(ec);
    if (ec)
    {
        netlog::info("get remote endpoint failed : {} ", ec.message().c_str());
        _host->close("update remote endpoint failed: " + ec.message());
    }
}

void SslTransport::set_ssl_server_file_path(std::string& path, std::string& key_path)
{
    try
    {
        _ssl_context.set_options(Asio::ssl::context::default_workarounds |
                                 Asio::ssl::context::no_sslv2 |
                                 Asio::ssl::context::no_sslv3 |
                                 Asio::ssl::context::tlsv12);

        if (_net_type == NET_TYPE::NT_SERVER)
        {
            _ssl_context.use_certificate_chain_file(path);
            _ssl_context.use_private_key_file(key_path, Asio::ssl::context::pem);
        }
        _socket = SSLSocket(_io_service, _ssl_context);
    }
    catch (const std::exception& e)
    {
        netlog::info("SSL configuration error: {}", e.what());
        throw;
    }
}

void SslTransport::set_ssl_client_file_path(std::string& path)
{
    try
    {
        _ssl_context.set_options(Asio::ssl::context::default_workarounds |
                                 Asio::ssl::context::no_sslv2 |
                                 Asio::ssl::context::no_sslv3 |
                                 Asio::ssl::context::tlsv12);

        if (_net_type == NET_TYPE::NT_CLIENT)
        {
            _ssl_context.load_verify_file(path);
            _ssl_context.set_verify_mode(Asio::ssl::verify_peer);
        }
        _socket = SSLSocket(_io_service, _ssl_context);
    }
    catch (const std::exception& e)
    {
        netlog::info("SSL configuration error: {}", e.what());
        throw;
    }
}

}
