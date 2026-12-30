module;
#include <google/protobuf/message.h>

#include <vector>
#include <memory>
#include <mutex>
#include <cstdint>
#include <cstddef>
#include <asio.hpp>
#include <ikcp.h>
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
import gb.base.log.net;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
namespace gb
{

static constexpr size_t kKcpListenerRecvBufferSize = 64 * 1024;

// 已关闭 conv 的墓碑保留时长：覆盖会话刚关闭时客户端仍在途的 ACK/重传包，
// 期间同 conv 的残留包一律丢弃；过期后允许复用（conv 为随机值，碰撞概率可忽略）。
static constexpr std::chrono::seconds kClosedConvTtl{30};
static constexpr std::chrono::seconds kClosedConvPurgeInterval{5};

// KCP 最小合法包长（24 字节头）
static constexpr std::size_t kKcpMinPacketSize = 24;

KcpListener::KcpListener(IoService& io, IoServicePoolPtr& io_service_pool, const Endpoint& endpoint)
    : _ios(io)
    , _io_service_pool(io_service_pool)
    , _endpoint(endpoint)
    , _socket(std::make_shared<Asio::ip::udp::socket>(io))
    , _is_closed(true)
{
}

KcpListener::KcpListener(IoServicePoolPtr& io_service_pool, const Endpoint& endpoint)
    : _ios(io_service_pool->GetIoService().second)
    , _io_service_pool(io_service_pool)
    , _endpoint(endpoint)
    , _socket(std::make_shared<Asio::ip::udp::socket>(_ios))
    , _is_closed(true)
{
}

KcpListener::~KcpListener()
{
    close();
}

void KcpListener::close()
{
    std::lock_guard<std::mutex> _lock(_close_mutex);
    if (_is_closed.load())
        return;
    _is_closed.store(true);

    Error_code ec;
    _socket->cancel(ec);
    _socket->close(ec);
    {
        std::lock_guard<std::mutex> lock(_kcp_map_mutex);
        _kcp_map.clear();
        _closed_convs.clear();
    }

    netlog::info("kcp listener closed: {}", EndpointToString(_endpoint));
}

bool KcpListener::is_close()
{
    std::lock_guard<std::mutex> _lock(_close_mutex);
    return _is_closed.load();
}

void KcpListener::set_create_callback(const callback_t& create_callback)
{
    _create_callback = create_callback;
}

void KcpListener::set_accept_callback(const callback_t& accept_callback)
{
    _accept_callback = accept_callback;
}

void KcpListener::set_accept_fail_callback(const fail_callback_t& accept_fail_callback)
{
    _accept_fail_callback = accept_fail_callback;
}

void KcpListener::set_flow_controller(const FlowControllerPtr& flow_controller)
{
    _flow_controller = flow_controller;
}

bool KcpListener::start_listen()
{
    Error_code ec;
    _socket->open(Asio::ip::udp::v4(), ec);
    if (ec)
    {
        netlog::info("kcp start_listen(): open failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }

    _socket->set_option(Asio::ip::udp::socket::reuse_address(true), ec);
    _socket->bind(Asio::ip::udp::endpoint(_endpoint.address(), _endpoint.port()), ec);
    if (ec)
    {
        netlog::info("kcp start_listen(): bind failed: {}: {}", EndpointToString(_endpoint), ec.message());
        return false;
    }
    _socket->non_blocking(true);

    _is_closed.store(false);
    StartReceive();

    netlog::info("kcp start_listen(): listen succeed: {}", EndpointToString(_endpoint));
    return true;
}

void KcpListener::StartReceive()
{
    if (_is_closed.load() || !_socket)
        return;

    auto buf = std::make_shared<std::vector<char>>(kKcpListenerRecvBufferSize);
    auto self = shared_from_this();
    _socket->async_receive_from(
        Asio::buffer(buf->data(), buf->size()),
        _sender_endpoint,
        [self, buf](const Error_code& ec, std::size_t bytes_transferred) {
            self->OnReceive(ec, bytes_transferred, buf);
        });
}

void KcpListener::PurgeClosedLocked(std::chrono::steady_clock::time_point now)
{
    if (now < _next_purge)
        return;
    _next_purge = now + kClosedConvPurgeInterval;

    for (auto it = _kcp_map.begin(); it != _kcp_map.end();)
    {
        auto session = it->second.lock();
        if (!session || session->is_closed())
        {
            _closed_convs[it->first] = now + kClosedConvTtl;
            it = _kcp_map.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (auto it = _closed_convs.begin(); it != _closed_convs.end();)
    {
        if (it->second <= now)
            it = _closed_convs.erase(it);
        else
            ++it;
    }
}

void KcpListener::OnReceive(const Error_code& ec,
                            std::size_t bytes_transferred,
                            const std::shared_ptr<std::vector<char>>& buf)
{
    if (_is_closed.load())
        return;

    if (!ec && bytes_transferred >= kKcpMinPacketSize)
    {
        uint32_t conv = ikcp_getconv(buf->data());

        // 先在锁内完成查表/建表，后续回调均在锁外执行
        SessionPtr session;
        bool is_new = false;
        bool dropped = false;
        {
            std::lock_guard<std::mutex> lock(_kcp_map_mutex);
            const auto now = std::chrono::steady_clock::now();
            PurgeClosedLocked(now);

            // 已关闭会话的残留包（ACK/重传等）：TTL 内直接丢弃，不重建会话，
            // 否则会得到一个未绑定玩家、永不被业务心跳回收的僵尸会话。
            auto closed_it = _closed_convs.find(conv);
            if (closed_it != _closed_convs.end())
            {
                if (closed_it->second > now)
                {
                    dropped = true;
                }
                else
                {
                    _closed_convs.erase(closed_it);
                }
            }

            if (!dropped)
            {
                auto it = _kcp_map.find(conv);
                if (it != _kcp_map.end())
                {
                    session = it->second.lock();
                    if (!session || session->is_closed())
                    {
                        // 会话已关闭/释放但仍有同 conv 的包到达：记墓碑并丢弃
                        _closed_convs[conv] = now + kClosedConvTtl;
                        _kcp_map.erase(it);
                        session.reset();
                        dropped = true;
                    }
                }
                if (!dropped && !session)
                {
                    auto [io_index, ios] = _io_service_pool->GetIoService();
                    session = std::make_shared<Session>(NET_TYPE::NT_SERVER, ios, Endpoint(), TRANSPORT_TYPE::KCP);
                    _kcp_map[conv] = session;
                    is_new = true;
                }
            }
        }

        if (dropped)
        {
            netlog::debug("kcp listener: drop stray packet for closed conv={}", conv);
        }
        else if (!is_new)
        {
            if (session && !session->is_closed())
            {
                auto data = buf;
                auto n = bytes_transferred;
                Asio::post(session->ioservice(), [session, data, n]() {
                    session->HandleKcpInput(data->data(), static_cast<int>(n));
                });
            }
        }
        else
        {
            auto self = shared_from_this();
            auto sender = _sender_endpoint;
            auto data = buf;
            auto n = bytes_transferred;
            Asio::post(session->ioservice(), [self, session, sender, conv, data, n]() {
                // 提前应用流控:与 TCP/SSL 一致,确保首个 trigger_receive 时已有限流配置
                if (self->_flow_controller)
                    session->set_flow_controller(self->_flow_controller);
                auto shared_socket = self->_socket;
                if (!session->SetupKcp(shared_socket, sender, conv))
                {
                    session->close("kcp setup failed");
                    return;
                }
                // 先完成传输层初始化并填充对端地址，回调里才能读取 remote_endpoint()
                session->update_remote_endpoint();
                if (self->_create_callback)
                    self->_create_callback(session);
                if (self->_accept_callback)
                    self->_accept_callback(session);
                session->HandleKcpInput(data->data(), static_cast<int>(n));
            });
        }
    }

    StartReceive();
}

}
