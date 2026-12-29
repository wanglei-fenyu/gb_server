// ============================================================================
// gb.net.stream : transport — ITransport 接口、ByteStream 与 TCP/SSL/KCP 传输实现
// ============================================================================
module;
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstdint>
#include <atomic>
#include <memory>
#include <cstddef>
#include <string>
#include <chrono>
#include <vector>
#include <ikcp.h>

export module gb.net.stream : transport;
import gb.base.buffer;
import gb.base.define;
import gb.net.base;
import :protocol;
import :flow_control;
export {
namespace gb
{

class ByteStream;

/**
 * 传输层抽象:TCP / SSL / KCP 统一接口
 *
 * ByteStream(门面)持有 unique_ptr<ITransport>,连接建立、读写均转发给 transport;
 * transport 通过 _host(ByteStream*) 回调门面的公共方法:
 *   - 连接成功     → _host->set_socket_connected()
 *   - 读/写完成    → _host->on_read_some / _host->on_write_some
 *   - 连接/握手失败 → _host->close(reason)
 *
 * 实现类在异步回调中持有 _host->shared_from_this(),保证 IO 完成前 ByteStream 不析构。
 */
class ITransport
{
public:
    virtual ~ITransport() = default;

    // 发起异步连接,成功后由实现调用 _host->set_socket_connected()
    virtual void async_connect(const Endpoint& remote_endpoint) = 0;

    // 关闭底层通道(仅 shutdown,不触发 on_closed;由 ByteStream::close 统一处理)
    virtual void close() = 0;

    // 连接建立后的选项配置(no_delay、local_endpoint 采集),失败返回 false 并已 close
    virtual bool set_connected_options(Endpoint& local_endpoint, bool no_delay) = 0;

    // 异步读写,完成后回调 _host->on_read_some / _host->on_write_some
    virtual void async_read_some(char* data, size_t size) = 0;
    virtual void async_write_some(const char* data, size_t size) = 0;

    // 底层 socket 访问(TCP 直接返回;SSL 返回 next_layer;KCP 返回占位 socket)
    virtual Socket& socket() = 0;

    // SSL socket 访问(仅 SslTransport 返回非空,用于服务端握手)
    virtual SSLSocket* ssl_socket() = 0;

    virtual bool is_ssl() const = 0;

    // 刷新对端地址(供日志/回调使用)
    virtual void update_remote_endpoint(Endpoint& remote_endpoint) = 0;

    // 绑定本地地址(仅 KcpTransport 需要;TCP 走 connect 内核绑定,默认空实现)
    virtual bool bind_local(const Endpoint& local_endpoint)
    {
        (void)local_endpoint;
        return true;
    }

    // 服务端共享 socket 接管(仅 KcpTransport 需要):绑定共享 udp socket + 对端 + conv,
    // 由 KcpListener 转发 HandleInput。TCP/SSL 默认不可用。
    virtual bool Setup(const std::shared_ptr<Asio::ip::udp::socket>& shared_socket,
                       const Asio::ip::udp::endpoint& remote,
                       uint32_t conv)
    {
        (void)shared_socket;
        (void)remote;
        (void)conv;
        return false;
    }
    virtual void HandleInput(const char* buf, int len)
    {
        (void)buf;
        (void)len;
    }

    // SSL 证书路径配置(默认空实现,仅 SslTransport 覆写)
    virtual void set_ssl_server_file_path(std::string& path, std::string& key_path) {}
    virtual void set_ssl_client_file_path(std::string& path) {}

protected:
    ByteStream* _host = nullptr;
};

}

namespace gb
{

//using namespace Asio;
//using Asio::ip::tcp;

class ByteStream : public std::enable_shared_from_this<ByteStream>
{
public:
    ByteStream(NET_TYPE net_type, IoService& ios, const Endpoint& endpoint, TRANSPORT_TYPE transport_type = TRANSPORT_TYPE::TCP);
    virtual ~ByteStream();

    bool no_delay();
    void   set_no_delay(bool no_delay);
    void set_read_buffer_base_block_factor(size_t factor);
    size_t read_buffer_base_block_factor();
    void set_write_buffer_base_block_factor(size_t factor);
    size_t write_buffer_base_block_factor();

    void close(const std::string& reason);

    void on_connect_timeout(const Error_code& error);
    
    void async_connect();

    void update_remote_endpoint();

    void set_socket_connected();

    Socket&    socket();
    SSLSocket* ssl_socket();
    IoService& ioservice();

    const Endpoint&   local_endpoint() const;
    const Endpoint& remote_endpoint() const;

    bool is_connecting() const;
    bool is_connected() const;
    bool is_closed() const;
    

    void reset_ticks(int64_t ticks, bool update_last_rw_ticks);
    int64_t last_rw_ticks();

    void    set_connect_timeout(int64_t timeout /* 毫秒 */);
    int64_t connect_timeout();

    bool is_ssl_socket() { return _transport->is_ssl(); }

    void set_ssl_server_file_path_impl(std::string& path, std::string& key_path);
    void set_ssl_client_file_path_impl(std::string& path);

    bool bind_local(const Endpoint& local_endpoint) { return _transport->bind_local(local_endpoint); }

    bool SetupKcp(const std::shared_ptr<Asio::ip::udp::socket>& shared_socket,
                  const Asio::ip::udp::endpoint& remote,
                  uint32_t conv)
    {
        return _transport->Setup(shared_socket, remote, conv);
    }
    void HandleKcpInput(const char* buf, int len) { _transport->HandleInput(buf, len); }

public:
    virtual bool trigger_receive() = 0;         // 触发接收，成功启动返回true
    virtual bool trigger_send() = 0;            // 触发发送，成功启动返回true
    
    void async_read_some(char* data, size_t size);           // 异步读取数据
    void async_write_some(const char* data, size_t size);    // 异步写入数据

    virtual bool on_connected() = 0;

    virtual void on_closed() = 0;

    virtual void on_read_some(const Error_code& error,std::size_t bytes_transferred) = 0;

    virtual void on_write_some(const Error_code& error,std::size_t bytes_transferred) = 0;

protected:
    NET_TYPE _net_type;

protected:
    IoService&  _io_service;
    Endpoint                              _local_endpoint;
    Endpoint                              _remote_endpoint;
    int64_t _ticks;
    int64_t _last_rw_ticks;
    bool                                  _no_delay;

    size_t _read_buffer_base_block_factor;
    size_t _write_buffer_base_block_factor;

private:
    Asio::steady_timer _timer;
    std::chrono::steady_clock::duration _connect_timeout;       // 连接超时持续时间
    std::atomic<NET_STSTUS>             _status;
    std::unique_ptr<ITransport>         _transport;
};


}

namespace gb
{

/**
 * TCP 传输实现:对应原 ByteStream 的 Socket 逻辑(纯搬运,无逻辑优化)
 */
class TcpTransport : public ITransport
{
public:
    TcpTransport(ByteStream* host, IoService& ios);
    virtual ~TcpTransport();

    virtual void async_connect(const Endpoint& remote_endpoint) override;
    virtual void close() override;
    virtual bool set_connected_options(Endpoint& local_endpoint, bool no_delay) override;
    virtual void async_read_some(char* data, size_t size) override;
    virtual void async_write_some(const char* data, size_t size) override;
    virtual Socket& socket() override;
    virtual SSLSocket* ssl_socket() override;
    virtual bool is_ssl() const override;
    virtual void update_remote_endpoint(Endpoint& remote_endpoint) override;

private:
    void on_connect(const Error_code& error);

private:
    Socket _socket;
};

}

namespace gb
{

/**
 * SSL/TLS 传输实现:对应原 SSLByteStream 逻辑(纯搬运,无逻辑优化)
 */
class SslTransport : public ITransport
{
public:
    SslTransport(ByteStream* host, NET_TYPE net_type, IoService& ios);
    virtual ~SslTransport();

    virtual void async_connect(const Endpoint& remote_endpoint) override;
    virtual void close() override;
    virtual bool set_connected_options(Endpoint& local_endpoint, bool no_delay) override;
    virtual void async_read_some(char* data, size_t size) override;
    virtual void async_write_some(const char* data, size_t size) override;
    virtual Socket& socket() override;
    virtual SSLSocket* ssl_socket() override;
    virtual bool is_ssl() const override;
    virtual void update_remote_endpoint(Endpoint& remote_endpoint) override;

    virtual void set_ssl_server_file_path(std::string& path, std::string& key_path) override;
    virtual void set_ssl_client_file_path(std::string& path) override;

private:
    void on_connect(const Error_code& error);
    void on_handshake(const Error_code& error);

private:
    IoService& _io_service;
    NET_TYPE   _net_type;
    SSLContext _ssl_context;
    SSLSocket  _socket;
};

}

namespace gb
{

// KCP 默认 conv(阶段 3 握手后由对端协商覆盖)
constexpr uint32_t kKcpDefaultConv = 0x4B435031; // "KCP1"

// 客户端连接时生成唯一 conv(服务端按 conv 区分多连接,碰撞概率 ~1/2^32)
inline uint32_t GenerateKcpConv()
{
    static std::atomic<uint32_t> seq{0};
    uint32_t t = static_cast<uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    uint32_t s = seq.fetch_add(1) + 1;
    uint32_t conv = t ^ (s << 16) ^ (s >> 16);
    return conv ? conv : 1;
}

/**
 * KCP(可靠 UDP)传输实现
 *
 * 数据通路:
 *   - 发送:async_write_some 追加到 _out_buffer → FlushOutput 按 mss 分段 ikcp_send;
 *           发送窗口满(ikcp_send < 0)时 hold,由 10ms update timer 推进;
 *           回调 _host->on_write_some 的字节数恒 > 0(MessageStream 不接受 0 字节回调,避免死循环)
 *   - 接收:常驻 async_receive_from → ikcp_input → ikcp_recv 排入 _in_buffer;
 *           async_read_some 时立即交付,或挂起 _pending_read 等待数据到达
 *   - 时钟:10ms steady_timer 驱动 ikcp_update(重传/超时/窗口推进)
 *   - 底层:共享 udp::socket(引用计数,阶段 3 服务端多连接复用同一端口),非阻塞 send_to
 *   - 加密:不加密(KCP 不承载 TLS),公网边界走既有 SslTransport;消息级 AEAD 
 *
 * 线程模型:所有操作(connect/read/write/timer/receive 回调)均在 _io_service 线程执行,
 * async_connect 通过 post 切到 io 线程,无锁。
 */
class KcpTransport : public ITransport
{
public:
    KcpTransport(ByteStream* host, IoService& ios, uint32_t conv);
    ~KcpTransport() override;

    void async_connect(const Endpoint& remote_endpoint) override;
    void close() override;
    bool set_connected_options(Endpoint& local_endpoint, bool no_delay) override;
    void async_read_some(char* data, size_t size) override;
    void async_write_some(const char* data, size_t size) override;
    Socket& socket() override;
    SSLSocket* ssl_socket() override;
    bool is_ssl() const override;
    void update_remote_endpoint(Endpoint& remote_endpoint) override;
    bool bind_local(const Endpoint& local_endpoint) override;

    // 服务端共享 socket 模式(KcpListener 分发):绑定共享 udp socket + 对端地址 + conv,
    // 之后由 KcpListener 调用 HandleInput 投递数据,不再自持接收循环
     bool Setup(const std::shared_ptr<Asio::ip::udp::socket>& shared_socket,
                const Asio::ip::udp::endpoint& remote,
                uint32_t conv) override;
    // 共享 socket 收包入口(必须在 transport 所属 io_context 线程调用,由 KcpListener post 过来)
     void HandleInput(const char* buf, int len) override;
    // 供 KcpListener 复用共享 socket 与目标 io_context
    std::shared_ptr<Asio::ip::udp::socket>& kcp_socket() { return _socket; }
    IoService& owner_io_service() { return _io_service; }

private:
    static int OutputCallback(const char* buf, int len, ikcpcb* kcp, void* user);
    int SendUdp(const char* buf, int len);

    void DoConnect(const Endpoint& remote_endpoint);

    void StartReceive();
    void OnReceive(const Error_code& ec, std::size_t bytes_transferred, const std::shared_ptr<std::vector<char>>& buf);
    void DrainInput();
    void TryDeliverRead();

    void StartUpdateTimer();
    void OnUpdate(const Error_code& ec);
    void FlushOutput();

    IoService& _io_service;
    std::shared_ptr<Asio::ip::udp::socket> _socket;
    Asio::ip::udp::endpoint _remote_udp_endpoint;
    uint32_t _conv;
    ikcpcb* _kcp;
    Asio::steady_timer _update_timer;
    bool _closed;

    // 接收:已由 KCP 排队、尚未被 async_read_some 取走的应用数据
    std::vector<char> _in_buffer;
    size_t _in_head;
    char* _pending_read;
    size_t _pending_read_size;

    // 发送:已提交(应用层认为已发出)但尚未送入 KCP 的应用数据;窗口满时 hold
    std::vector<char> _out_buffer;
    size_t _out_head;
    bool _flushing;

    // 占位 tcp socket:仅满足接口一致性(KCP 不参与 async_accept)
    Asio::ip::tcp::socket _placeholder_socket;
};

}
} // export
