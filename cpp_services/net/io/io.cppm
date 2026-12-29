// ============================================================================
// gb.net.io — gb_net/gb_script 头文件合并模块（S5）
// 源：network/io/message_meta.h, network/io/buffer_pack.hpp, network/io/io_service_pool.h, network/io/process_io_context.h, network/io/timer_worker.h, network/io/session.h, network/io/handle_interface.h, network/io/listener.h, network/io/kcp_listener.h, network/io/server.h, network/io/client.h
// ============================================================================
module;
#include <chrono>
#include <set>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <source_location>
#include <asio.hpp>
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
#include <mutex>
#include <optional>
#include <memory>
#include <unordered_map>

export module gb.net.io;
export import gb.base.buffer;
export import gb.base.define;
export import gb.base.log;
export import gb.base.msgpack;
export import gb.net.base;
export import gb.net.stream;
export import gb.base.proto_fwd;
export {
namespace gb
{

enum MsgMode : uint8_t
{
    Msg      = 0, // 普通消息
    Request  = 1,
    Response = 2,
};

/// ═══════════════════════════════════════════════════════════════════════
/// Meta — 消息头
///
/// user_unique_id 是用户/玩家标识（玩家 ID / NPC ID），完整 64 位。
/// 玩家当前所在场景 ID 通过 PlayerSceneMap 在服务端内存中映射。
///
/// 线协议固定 30 字节（kMetaWireSize），TCP/KCP 帧与 NATS 消息体前缀一致。
/// trace 不走 Meta：NATS 用消息头 X-Trace-Id，TCP/KCP 帧不传播帧内 trace。
///
/// 使用 #pragma pack(1) 确保紧凑布局（1字节对齐）
/// ═══════════════════════════════════════════════════════════════════════
inline constexpr size_t kMetaWireSize = 1 + 8 + 4 + 1 + 8 + 8; // 30，固定头

#pragma pack(push, 1)
struct Meta
{
    MsgMode      mode{Msg};         // 消息模式 msg rpc rpc回复
    uint64_t     user_unique_id{0}; // 用户/玩家唯一标识（上下文）
    uint32_t     type{0};           // 消息类型
    CompressType compress_type{CompressTypeNone};   // 压缩类型
    uint64_t     method{0};         // rpc方法
    uint64_t     sequence{0};       // rpc序列号
};
#pragma pack(pop)

static_assert(sizeof(Meta) == kMetaWireSize, "Meta 必须固定 30 字节，与线协议一致");

inline bool ReadMeta(google::protobuf::io::ZeroCopyInputStream* input, Meta& meta, size_t meta_size) {
    // 只接受固定 30 字节 Meta；其余长度一律拒绝，禁止按报文声明长度越界拷贝
    if (input == nullptr || meta_size != kMetaWireSize)
    {
        gb::log::Error(std::source_location::current(), "ReadMeta: invalid meta_size={} (expected {})", meta_size, kMetaWireSize);
        return false;
    }

    // ReadBuffer 是按 TCP 读边界分块的，Meta 可能跨多块；
    // 逐块拼接，最后退回当前块中属于消息体的多余字节。
    char   buf[sizeof(Meta)]{};
    size_t got = 0;
    while (got < meta_size)
    {
        const void* data = nullptr;
        int         size = 0;
        if (!input->Next(&data, &size) || data == nullptr || size <= 0)
        {
            gb::log::Error(std::source_location::current(), "ReadMeta: insufficient data, got={}, need={}", got, meta_size);
            return false;
        }
        const size_t take = std::min(static_cast<size_t>(size), meta_size - got);
        std::memcpy(buf + got, data, take);
        got += take;
        if (take < static_cast<size_t>(size))
        {
            input->BackUp(size - static_cast<int>(take));
            break;
        }
    }
    std::memcpy(&meta, buf, meta_size);
    return true;
}


}

namespace gb
{

template<typename ...Args>
ReadBufferPtr PackBuffer(Args& ...args)
{
    std::tuple<Args...> tu = std::forward_as_tuple(args...); // Args& 重载：保持左值，避免意外移动实参
    ReadBufferPtr       read_buffer(new ReadBuffer());
    WriteBuffer         write_buffer;
    if constexpr (1 == sizeof...(Args))
    {
        auto& arg = std::get<0>(tu);
        if constexpr (std::is_base_of_v<google::protobuf::Message, typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
        {
            if constexpr (std::is_pointer_v<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>)
            {
                arg->SerializeToZeroCopyStream(&write_buffer);
            }
            else
            {
                arg.SerializeToZeroCopyStream(&write_buffer);
            }
        }
        else if constexpr (std::is_same_v<ReadBufferPtr,typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
		{
			return arg;
		}
        else
        {
            std::vector<uint8_t> data = gb::msgpack::pack(arg); // 左值实参不可被移动
			if (!data.empty())
			{
                write_buffer.Append((char*)data.data(), (int)data.size());
			}

        }
    }
    else
    {
        std::vector<uint8_t> data = gb::msgpack::pack(std::move(tu));
        if (!data.empty())
        {
            write_buffer.Append((char*)data.data(), (int)data.size());
        }
    }

    write_buffer.SwapOut(read_buffer.get());
    return read_buffer;

}

template<typename ...Args>
ReadBufferPtr PackBuffer(Args&& ...args)
{
    std::tuple<Args &&...> tu = std::forward_as_tuple(std::forward<Args>(args)...);
    ReadBufferPtr       read_buffer(new ReadBuffer());
    WriteBuffer         write_buffer;
    if constexpr (1 == sizeof...(Args))
    {
        auto& arg = std::get<0>(tu);
        if constexpr (std::is_base_of_v<google::protobuf::Message, typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
        {
            if constexpr (std::is_pointer_v<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>)
            {
                arg->SerializeToZeroCopyStream(&write_buffer);
            }
            else
            {
                arg.SerializeToZeroCopyStream(&write_buffer);
            }
        }
		else if constexpr (std::is_same_v<ReadBufferPtr,typename std::decay_t<std::remove_pointer_t<std::decay_t<std::tuple_element_t<0, decltype(tu)>>>>>)
		{
			return arg;
		}
        else
        {
            std::vector<uint8_t> data = msgpack::pack(std::forward<typename std::decay_t<std::tuple_element_t<0, decltype(tu)>>>(arg));
			if (!data.empty())
			{
                write_buffer.Append((char*)data.data(), (int)data.size());
			}

        }
    }
    else
    {
        std::vector<uint8_t> data = msgpack::pack(std::move(tu));
        if (!data.empty())
        {
            write_buffer.Append((char*)data.data(), (int)data.size());
        }
    }

    write_buffer.SwapOut(read_buffer.get());
    return read_buffer;

}



}

namespace gb
{

template <typename F>
concept FUNC = requires () { std::is_function<F>::value; };

class IoWorker : public std::enable_shared_from_this<IoWorker>
{
	using ThreadPtr = std::unique_ptr<std::thread>;
public:
	IoWorker();
	virtual ~IoWorker();
public:
	void OnStart();
	void Run();
	void Stop();
	void GracefulStop();
	IoService& GetIoContext() { return m_ioContext_; }

public:
	uint32_t GetWorkerId();
	bool IsShuttingDown() const { return shutting_down_.load(); }

private:
	IoService			 m_ioContext_;
	IoServiceStrand		 m_ioContextStrand_;
	
	ThreadPtr    m_threadPtr_;
	std::atomic<bool> shutting_down_{false};
	bool              m_exited_{false};
	std::mutex        m_exit_mutex_;
	std::condition_variable m_exit_cv_;
    std::optional<Asio::executor_work_guard<IoService::executor_type>> work_guard_;
};

using IoWorkerPtr = std::shared_ptr<IoWorker>;

class IoServicePool 
{
public:
    IoServicePool(size_t workerNum = 4);

public:
	size_t GetWorkerCount() { return m_workers.size(); }
	IoWorkerPtr GetWorker(int index);
	IoWorkerPtr GetWorkerById(uint32_t id);
	std::pair<int,IoService&> GetIoService();
    const std::vector<IoWorkerPtr>&    Workers() const;
	void Stop();
	void GracefulStop();
    void Run();

public:
	

private:
	std::vector<IoWorkerPtr> m_workers;
	std::map<uint32_t, IoWorkerPtr> m_worker_map;			//key 线程id
    std::atomic<size_t> _next_service{0};
};


using IoServicePoolPtr = std::shared_ptr<IoServicePool>;
}

namespace gb
{

class IoServicePool;

/// 进程级共享 IO 池注册表。
///
/// 服务器进程（ServerApp）在 Server::Start() 之后把整个 IO 池注册进来，
/// 中间件（Redis/PG）通过 TryGet() 轮询获取池中的 io_context
/// （每次调用返回下一个 worker 的上下文，操作分散到整个池，避免集中到单个线程）。
/// 非服务器进程（db_test 等）未注册时 TryGet() 返回 nullptr，
/// 中间件回退到自建 io_context + 后台线程。
///
/// 生命周期：池由 ServerImpl 持有，进程退出时随 server_ 析构（~ServerImpl → Stop()）。
/// 中间件在受控关闭阶段（CloseRedisPool/ClosePgConnection）使用它时池必然还活着，
/// 且此处以 shared_ptr 持有，进一步保证池对象不会提前销毁。
class ProcessIoContext
{
public:
    static void Set(const std::shared_ptr<IoServicePool>& pool);

    /// 清除注册（关闭阶段调用，释放对 IO 池的额外持有）
    static void Clear();

    /// 轮询获取池中一个 io_context；未注册时返回 nullptr。
    static Asio::io_context* TryGet();

    /// 是否已注册共享 IO 池（纯检查，不推进轮询）。
    static bool HasPool();

private:
    static std::shared_ptr<IoServicePool>& Storage();
};

} // namespace gb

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

namespace gb
{
class Session : public MessageStream 
{
public:
    using session_connected_callback_t = std::function<void(const std::shared_ptr<Session>&)>;
    using session_closed_callback_t = std::function<void(const std::shared_ptr<Session>&)>;
	using session_received_callback_t = std::function<void(const std::shared_ptr<Session>&,const ReadBufferPtr&,int,int64_t)>;
	using session_sent_callback_t = std::function<void(const std::shared_ptr<Session>&,const ReadBufferPtr&)>;


public:
    Session(NET_TYPE net_type, IoService& ios, const Endpoint& endpoint, TRANSPORT_TYPE transport_type = TRANSPORT_TYPE::TCP);
    virtual ~Session();

public:
    void Send(const Meta* meta);
    void Send(const Meta* meta, const google::protobuf::Message* message);
    void Send(const Meta* meta, const std::vector<uint8_t>& data);
    void Send(const Meta* meta, std::string_view data);
    void Send(const Meta* meta, const char* data,std::size_t size);
    void Send(const Meta* meta, const ReadBufferPtr& buffer);

public:
    void set_connected_callback(session_connected_callback_t call_bcak);
    void set_closed_callback(session_closed_callback_t call_bcak);
    void set_received_callback(session_received_callback_t call_bcak);
    void set_sent_callback(session_sent_callback_t call_bcak);

public:
    void ShutDown();
    void StartHeartbeat(duration_t  _time_duration);
    void OnHeartbeat(const Error_code& ec);

protected:
    virtual bool on_sending(const ReadBufferPtr& message) override;
    virtual void on_sent(const ReadBufferPtr& message) override;
    virtual void on_send_failed(std::string_view peason,const ReadBufferPtr& message) override;
    virtual void on_received(const ReadBufferPtr& message,int meta_size,int64_t data_size) override;
    virtual bool on_connected() override;
    virtual void on_closed() override;
        
public:
    

private:
    void ScheduleHeartbeatWait();

private:
    session_connected_callback_t _connected_callback;
    session_closed_callback_t    _closed_callback;
    session_received_callback_t  _received_callback;
    session_sent_callback_t      _sent_callbcak;

    Asio::steady_timer           _heartbeat_timer;
    duration_t                   _heartbeat_duration;
    std::atomic<bool>            _start_heartbeat;

};

struct FlowControlItem
{
	int token; // 总是 <= 0
	Session* session;
	
	FlowControlItem(int t, Session* s) : token(t), session(s) {}

	// 越接近0优先级越高
	bool operator<(const FlowControlItem& o) const 
	{
		return token > o.token;
	}
};


using SessionPtr = std::shared_ptr<Session>;
using SessionWPtr = std::weak_ptr<Session>;

}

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
 *   - conv 即会话 key;连接关闭后残留表项由下次同 conv 收包时懒清理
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
    std::unordered_map<uint32_t, SessionPtr> _kcp_map;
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

namespace gb
{

struct ServerOptions
{
    //int work_thread_num;        //网络处理线程数
    int max_connection_count;   //允许的最大连接数量 -1没有限制
    int keep_alive_time;        //保持连接的时间 -1没有限制
    int max_pending_buffer_size;//一个连接等待发送队列最大缓冲区 单位MB 0表示没有缓冲区 默认100MB

    //网络吞吐 -1表示没有限制
    int max_throughput_in;
    int max_throughput_out;
    
    size_t io_service_pool_size; //实际网络处理线程数

    //一个基本块64B 默认是 4 64<<4 1024B
    size_t write_buffer_base_block_factor;
    size_t read_buffer_base_block_factor;  
    
    bool no_delay;  //默认true  

    TRANSPORT_TYPE transport_type;  // 传输层类型:TCP / SSL / KCP

    std::string ssl_cert_file;  // SSL证书链文件路径（仅SSL传输时需要）
    std::string ssl_key_file;   // SSL私钥文件路径（仅SSL传输时需要）

	ServerOptions()
	//: work_thread_num(8)
	: max_connection_count(-1)
	, keep_alive_time(-1)
	, max_pending_buffer_size(100)
	, max_throughput_in(-1)
	, max_throughput_out(-1)
	, io_service_pool_size(4)
	, write_buffer_base_block_factor(4)
	, read_buffer_base_block_factor(9)
	, no_delay(true)
	, transport_type(TRANSPORT_TYPE::TCP)
    {}
};



class ServerImpl :public std::enable_shared_from_this<ServerImpl>
{
public:
    inline static const int MAINTAIN_INTERVAL_IN_MS = 100;     //维护间隔 100ms

public:
    ServerImpl(const ServerOptions& options);
    virtual ~ServerImpl();

    bool Start(std::string_view server_address);
    void Stop();

    time_point_t GetStartTime();

    ServerOptions GetOptions();

    void ResetOptions(const ServerOptions& options);
    
    int ConnectionCount();

    void GetPendingStat(int64_t* pending_message_count, int64_t* pending_buffer_size, int64_t* pending_data_size);

    bool IsListening();

    bool ReStartListen();

    IoServicePoolPtr GetIoServicePool();

public:
    void SetReceivedCallBack(Session::session_received_callback_t callback);
    void SetConnnectCallBack(Session::session_connected_callback_t callback);
    void SetCloseCallBack(Session::session_closed_callback_t callback);

private:
    void OnCreated(const SessionPtr& session);

    void OnAccepted(const SessionPtr& session);

    void OnAcceptedFailed(NET_ErrorCode error_code, const std::string_view reason);

    void OnReceived(const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size,int64_t data_size);

    void OnClosed(const SessionPtr& stream);

    void StopSession();
    void ClearSession();

    /// 重建监听器（调用方必须已持有 _start_stop_mutex）
    bool ReStartListenLocked();

    void TimerMaintain(const time_point_t& now);


private:
    IoServicePoolPtr _io_service_pool;
    Endpoint      _listen_endpoint;
    ListenerPtr   _listener;
    KcpListenerPtr _kcp_listener;
    ServerOptions _options;

    std::atomic<bool> _is_runing;
    time_point_t _start_time;
    int64_t _ticks_per_second;
    int64_t _last_maintain_ticks;
    int64_t _last_restart_listen_ticks;
    int64_t _last_switch_stat_slot_ticks;
    int64_t _last_print_connection_ticks;
    int64_t _restart_listen_interval_ticks;
    std::mutex _start_stop_mutex;

    int64_t _slice_count;
    int64_t _slice_quota_in;
    int64_t _slice_quota_out;
    int64_t _max_pending_buffer_size;
    int64_t _keep_alive_ticks;
    
    FlowControllerPtr _flow_controller;

    std::set<SessionPtr> _session_set;
    std::mutex           _session_set_mutex;
    
    TimerWorkerPtr  _timer_worker;
    IoWorkerPtr _maintain_thread;

private:
    Session::session_received_callback_t  _received_callback;
    Session::session_connected_callback_t _connected_callback; 
    Session::session_closed_callback_t    _close_callback;

    ServerImpl(const ServerImpl&) = delete;
    ServerImpl& operator=(const ServerImpl&) = delete;
    
};


class Server : public HandleInterface
{

public:
    explicit Server(const ServerOptions& option = ServerOptions());
    virtual ~Server();
    
    bool Start(const std::string& server_address);
    void Stop();

    ServerOptions GetOptions();
    void ResetOptions(const ServerOptions& options);

    int ConnectionCount();
    bool IsListening();

    const std::shared_ptr<ServerImpl>& impl(); 
    
    virtual void SetReceivedCallBack(Session::session_received_callback_t callback) override;
    virtual void SetConnnectCallBack(Session::session_connected_callback_t callback) override;
    virtual void SetCloseCallBack(Session::session_closed_callback_t callback) override;
    
    IoServicePoolPtr GetIoServicePool();

private:
    
    std::shared_ptr<ServerImpl> _impl;
};

}

namespace gb
{
struct ClientOptions
{
    int work_thread_num;        //网络处理线程数
    int callback_thread_num;
    int keep_alive_time;        //保持连接的时间 -1没有限制
    int max_pending_buffer_size;//一个连接等待发送队列最大缓冲区 单位MB 0表示没有缓冲区 默认100MB

    //网络吞吐 -1表示没有限制
    int max_throughput_in;
    int max_throughput_out;
    
    int connect_timeout;  //连接超时时间，-1表示没有限制
    
    bool no_delay;  //默认true

    TRANSPORT_TYPE transport_type;  // 传输层类型: TCP / SSL / KCP

    std::string ssl_ca_file;  // SSL CA证书文件路径（仅SSL传输时需要）

	ClientOptions()
	: work_thread_num(4)
    , callback_thread_num(4)
	, keep_alive_time(-1)
	, max_pending_buffer_size(100)
	, max_throughput_in(-1)
	, max_throughput_out(-1)
    , connect_timeout(-1)
	, no_delay(true)
    , transport_type(TRANSPORT_TYPE::TCP)
    {}
};



class ClientImpl : public std::enable_shared_from_this<ClientImpl>
{
public:
    inline static const int MAINTAIN_INTERVAL_IN_MS = 500;
public:
    explicit ClientImpl(const ClientOptions& options);
    virtual ~ClientImpl();

    void Start();

    void Stop();

    ClientOptions GetOptions();
    IoServicePoolPtr GetIoServicePool();

    void Connect(uint64_t key, std::string_view address);
    void Connect(CONNECT_TYPE type, std::string_view address);
    void Connect(CONNECT_TYPE type, uint32_t id, std::string_view address);
    const SessionPtr GetSession(uint64_t key);
    const SessionPtr GetSession(CONNECT_TYPE type);

    void ResetOptions(const ClientOptions& options);

    int ConnectionCount();

    bool ResolveAddressByStr(const std::string& address, Endpoint* endpoint);

public:
    void SetReceivedCallBack(Session::session_received_callback_t callback);
    void SetConnectCallBack(Session::session_connected_callback_t callback);
    void SetCloseCallBack(Session::session_closed_callback_t callback);

private:
    SessionPtr FindOrCreateStream(const Endpoint& remote_endpoint);

	void OnClosed(const SessionPtr& session);
    void OnConnected(const SessionPtr& session);
    void OnReceived(const SessionPtr& session, const ReadBufferPtr& message, int meta_size, int64_t data_size);

    void StopSessions();

    void ClearSessions();

    void TimerMaintain(const time_point_t& now);


private:
    ClientOptions _options;
    bool          _is_runing;
    std::mutex    _start_stop_mutex;
    std::atomic<int64_t> _next_request_id;
    
    time_point_t _epoch_time;
    int64_t      _ticks_per_second;
    int64_t      _last_maintain_ticks;
    int64_t      _last_print_connection_ticks;

    int64_t _slice_count;
    int64_t _slice_quota_in;
    int64_t _slice_quota_out;
    int64_t _max_pending_buffer_size;
    int64_t _keep_alive_ticks;
    
    FlowControllerPtr _flow_controller;
    
    IoServicePoolPtr _io_service_pool;
    IoWorkerPtr         _maintain_thread;
    TimerWorkerPtr _timer_worker;
    
    std::map<Endpoint, SessionPtr> _session_map;
    std::mutex                     _session_map_mutex;

    std::map<uint64_t, SessionPtr> _session_key_map;
    std::mutex                     _session_key_map_mutex;

private:
    Session::session_received_callback_t  _received_callback;
    Session::session_connected_callback_t _connected_callback; 
    Session::session_closed_callback_t    _close_callback;
    ClientImpl(const ClientImpl&) = delete;
    ClientImpl& operator=(const ClientImpl&) = delete;
};



class Client : public HandleInterface
{
public:
    explicit Client(const ClientOptions& options = ClientOptions());
    virtual ~Client();

    ClientOptions GetOptions();

    void ResetOptions(const ClientOptions& options);

    int ConnectionCount();

    void Shutdown();

public:
    void Send(uint64_t key, Meta* meta);
    void Send(uint64_t key,const Meta* meta, const google::protobuf::Message* message);
    void Send(uint64_t key,const Meta* meta, const std::vector<uint8_t>& data);
    void Send(uint64_t key,const Meta* meta, std::string_view data);
    void Send(uint64_t key,const Meta* meta, const char* data,std::size_t size);
    void Send(uint64_t key,const Meta* meta, const ReadBufferPtr& buffer);

public:
    virtual void SetReceivedCallBack(Session::session_received_callback_t callback) override;
    virtual void SetConnnectCallBack(Session::session_connected_callback_t callback) override;
    virtual void SetCloseCallBack(Session::session_closed_callback_t callback) override;

public:
    const SessionPtr GetSession(uint64_t key);
    const SessionPtr GetSession(CONNECT_TYPE type);
    IoServicePoolPtr GetIoServicePool();
    void Connect(uint64_t key, std::string_view address);
    void Connect(CONNECT_TYPE type, std::string_view address);
    void Connect(CONNECT_TYPE type, uint32_t id, std::string_view address);
public:
    const std::shared_ptr<ClientImpl>& impl() const; 

private:

    std::shared_ptr<ClientImpl> _impl;
};

}
} // export
