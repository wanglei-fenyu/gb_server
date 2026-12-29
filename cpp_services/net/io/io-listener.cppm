// ============================================================================
// gb.net.io : listener — HandleInterface、Listener 与 KcpListener
// ============================================================================
module;
#include <chrono>
#include <vector>
#include <source_location>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <functional>
#include <atomic>
#include <mutex>
#include <memory>
#include <unordered_map>

export module gb.net.io : listener;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
import gb.base.proto_fwd;
import :io_pool;
import :session;
import :protocol;
export {
namespace gb
{

	struct HandleInterface
	{
		virtual void SetReceivedCallBack(Session::session_received_callback_t callback) = 0;
		virtual void SetConnnectCallBack(Session::session_connected_callback_t callback) = 0;
		virtual void SetCloseCallBack(Session::session_closed_callback_t callback) = 0;
	};



}

namespace gb
{

class Listener : public std::enable_shared_from_this<Listener>
{
    using callback_t = std::function<void(SessionPtr)>;     
    using fail_callback_t = std::function<void(NET_ErrorCode,std::string_view /*原因*/)>;

public:
	static const int LISTEN_MAX_CONNECTIONS = 4096;

public:
    Listener(IoService& io, IoServicePoolPtr& io_service_pool, const Endpoint& endpoint, TRANSPORT_TYPE transport_type = TRANSPORT_TYPE::TCP);
    Listener(IoServicePoolPtr& io_service_pool, const Endpoint& endpoint, TRANSPORT_TYPE transport_type = TRANSPORT_TYPE::TCP);
    virtual ~Listener();

    void close();
    bool is_close();
    void set_create_callback(const callback_t& create_callback);
    void set_accept_callback(const callback_t& accept_callback);
    void set_accept_fail_callback(const fail_callback_t& accept_fail_callback);
    bool start_listen();

private:
    void async_accept();
    void on_accept(const SessionPtr& session, const Error_code& ec);
    /// accept 发生瞬时错误时的退避重试（不关闭监听器）
    void schedule_accept_retry(std::chrono::milliseconds delay);

private:
    IoService& _ios;
    IoServicePoolPtr& _io_service_pool;
    Endpoint   _endpoint;
    Acceptor   _acceptor;
    TRANSPORT_TYPE _transport_type;
    Asio::steady_timer _retry_timer;

    callback_t _create_callback;
    callback_t _accept_callback;
    fail_callback_t _accept_fail_callback;

    std::atomic<bool> _is_closed;
    std::mutex        _close_mutex;

	Listener(const Listener&) = delete;
	Listener& operator=(const Listener&) = delete;
};

using ListenerPtr = std::shared_ptr<Listener>;
}

namespace gb
{

/**
 * KCP 服务端监听器:单个共享 udp socket 常驻接收循环,按 conv 分发到各 KcpTransport
 *
 * 连接建立(无显式 SYN/ACK):
 *   - 客户端 KcpTransport 用随机 conv 发首个 KCP 包(SYN 段含 conv)
 *   - 本监听器收到未知 conv → 创建新 Session(KcpTransport 复用共享 socket)
 *     → post 到该 Session 的 io_context 完成 Setup + 回调,再投递首包
 *   - conv 即会话 key;会话关闭后表项持弱引用,对象释放后下次收包或
 *     lock 失败时懒清理(不阻止已关闭会话回收,也不占连接对象生命周期)
 *
 * 线程模型:_kcp_map 只在监听器 io_context 线程读写(无锁);
 * Setup/HandleInput 一律 post 到各 Session 自己的 io_context,避免与 update timer 竞争
 */
class KcpListener : public std::enable_shared_from_this<KcpListener>
{
    using callback_t = std::function<void(SessionPtr)>;
    using fail_callback_t = std::function<void(NET_ErrorCode, std::string_view)>;

public:
    KcpListener(IoService& io, IoServicePoolPtr& io_service_pool, const Endpoint& endpoint);
    KcpListener(IoServicePoolPtr& io_service_pool, const Endpoint& endpoint);
    virtual ~KcpListener();

    void close();
    bool is_close();
    void set_create_callback(const callback_t& create_callback);
    void set_accept_callback(const callback_t& accept_callback);
    void set_accept_fail_callback(const fail_callback_t& accept_fail_callback);
    // 设置新建会话的流量控制器(在 SetupKcp 之前应用,与 TCP/SSL 行为一致)
    void set_flow_controller(const FlowControllerPtr& flow_controller);
    bool start_listen();

private:
    void StartReceive();
    void OnReceive(const Error_code& ec,
                   std::size_t bytes_transferred,
                   const std::shared_ptr<std::vector<char>>& buf);

private:
    IoService& _ios;
    IoServicePoolPtr& _io_service_pool;
    Endpoint _endpoint;
    std::shared_ptr<Asio::ip::udp::socket> _socket;
    Asio::ip::udp::endpoint _sender_endpoint;
    std::unordered_map<uint32_t, std::weak_ptr<Session>> _kcp_map;
    std::mutex _kcp_map_mutex;

    callback_t _create_callback;
    callback_t _accept_callback;
    fail_callback_t _accept_fail_callback;

    FlowControllerPtr _flow_controller;

    std::atomic<bool> _is_closed;
    std::mutex _close_mutex;

    KcpListener(const KcpListener&) = delete;
    KcpListener& operator=(const KcpListener&) = delete;
};

using KcpListenerPtr = std::shared_ptr<KcpListener>;
}
} // export
