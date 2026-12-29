// ============================================================================
// gb.net.io : session — Session 连接会话与流控项
// ============================================================================
module;
#include <vector>
#include <source_location>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <atomic>
#include <memory>

export module gb.net.io : session;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
import gb.base.proto_fwd;
import :protocol;
export {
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
} // export
