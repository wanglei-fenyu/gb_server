module;

#include <string>
#include <string_view>
#include <memory>
#include <mutex>
#include <algorithm>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <queue>
#include <deque>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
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




 MessageStream::MessageStream(NET_TYPE net_type, IoService& io_service, const Endpoint& endpoint, TRANSPORT_TYPE transport_type)
 	: ByteStream(net_type,io_service,endpoint, transport_type)
	, _pending_message_count(0)
	, _pending_data_size(0)
	, _pending_buffer_size(0)
	, _swapped_message_count(0)
	, _swapped_data_size(0)
	, _swapped_buffer_size(0)
	// 默认不限流:TCP/SSL 会话由 Server/Client 通过 set_flow_controller 覆盖,
	// KcpListener 创建的 KCP 会话未显式设置,直接使用默认(否则 try_start_receive 空指针崩溃)
	, _flow_controller(std::make_shared<FlowController>(true, -1, true, -1))
	, _max_pending_buffer_size(0)
	, _read_quota_token(1)
	, _write_quota_token(1)
	, _total_sent_count(0)
	, _total_sent_size(0)
	, _total_received_count(0)
	, _total_received_size(0)
	, _sent_size(0)
	, _sending_data(nullptr)
	, _sending_size(0)
	, _received_message_size(0)
	, _received_header_size(0)
	, _receiving_header_identified(false)
	, _tran_buf(nullptr)
	, _receiving_data(nullptr)
	, _receiving_size(0)
	, _send_token(TOKEN_FREE)
	, _receive_token(TOKEN_FREE)
{
}

 MessageStream::~MessageStream()
{
	 if (_tran_buf != nullptr)
	 {
         TranBufPool::free(_tran_buf);
         _tran_buf = nullptr;
	 }
 }

void MessageStream::async_send_message(const ReadBufferPtr& message)
{
	if (is_closed())
	{
        on_send_failed("status is close", message);
        return;
	}

	// 入队是线程安全的（_mutex）；真正读写发送状态、启动 async_write 必须回到所属
	// io_context 线程执行（调用方可能来自任意 Worker 线程）。即使此刻发送方恰好
	// 释放令牌，本次 post 也会重新拉起发送，不会遗漏唤醒。
	put_into_pending_queue(message);
    auto self = std::static_pointer_cast<MessageStream>(shared_from_this());
    Asio::post(ioservice(), [self]() {
        if (self->is_closed())
            return;
        self->try_start_send();
    });
}

void MessageStream::set_flow_controller(const FlowControllerPtr& flow_controller)
{
	_flow_controller = flow_controller;
}

void MessageStream::PauseReceive()
{
    // 暂停读（原子：保存原配额配置 + 置 no_limit=false + 配额归零）：
    // 在途读完成后 try_start_receive 的 acquire 返回 <= 0 → 停读。
    // 不打断在途读，由读链自然停止，避免与 IO 线程竞争接收令牌。
    // 注意：不能仅 reset_read_quota(false, 0)——
    //   1. 默认配置（max_throughput_in == -1 → no_limit=true）下 acquire 恒成功，停读不生效；
    //   2. 限流配置（no_limit=false, quota=N）下周期 recharge 会把配额充正复活。
    // 因此暂停/恢复由 FlowController::pause_read/resume_read 成对处理。
    _flow_controller->pause_read();
}

void MessageStream::ResumeReceive()
{
    // 恢复 pause_read 保存的原读配额配置（原子）
    _flow_controller->resume_read();
    // 恢复读链涉及 _read_quota_token/_receive_token/_receiving_data 与 async_read_some，
    // 统一 post 回所属 IO 线程：Worker 线程直接操作 socket 读状态不安全（DES-09）。
    auto self = std::static_pointer_cast<MessageStream>(shared_from_this());
    Asio::post(ioservice(), [self]() {
        if (self->is_closed())
            return;
        // 死链场景（acquire 失败时 _read_quota_token 已被置负且无在途读）：
        // 置正令牌并重新拉起读链。活链场景不写令牌，由 IO 线程在途读完成后自然续读。
        if (self->_read_quota_token <= 0)
        {
            self->_read_quota_token = 1;
            self->try_start_receive();
        }
    });
}

void MessageStream::set_max_pending_buffer_size(int64_t max_pending_buffer_size)
{
    _max_pending_buffer_size = max_pending_buffer_size;
}

int64_t MessageStream::max_pending_buffer_size() const
{
    return _max_pending_buffer_size;
}

int64_t MessageStream::pending_message_count() const
{
    return _pending_message_count + _swapped_message_count;
}

int64_t MessageStream::pending_data_size() const
{
    return _pending_data_size + _swapped_data_size;
}

int64_t MessageStream::pending_buffer_size() const
{
    return _pending_buffer_size + _swapped_buffer_size;
}

bool MessageStream::trigger_receive()
{
    _read_quota_token = 1;
    return try_start_receive();
}

bool MessageStream::trigger_send()
{
    _write_quota_token = 1;
    return try_start_send();
}

int MessageStream::read_quota_token() const
{
    return _read_quota_token;
}

int MessageStream::write_quota_token() const
{
    return _write_quota_token;
}

void MessageStream::set_ssl_server_file_path(std::string& path, std::string& key_path)
{
    set_ssl_server_file_path_impl(path, key_path);
}

void MessageStream::set_ssl_client_file_path(std::string& path)
{
    set_ssl_client_file_path_impl(path);
}

//bool MessageStream::on_sending(const ReadBufferPtr& message)
//{
//}
//
//void MessageStream::on_sent(const ReadBufferPtr& message)
//{
//}
//
//void MessageStream::on_send_failed(std::string_view reason, const ReadBufferPtr& message)
//{
//}
//
//void MessageStream::on_received(const ReadBufferPtr& message, int meta_size, int64_t data_size)
//{
//}

bool MessageStream::on_connected()
{
	// 重置接收环境并分配传输缓冲区
    reset_receiving_env();
	if (!reset_tran_buf())
	{
        close("out of memory");
        return false;
	}
    return true;
}

void MessageStream::on_read_some(const Error_code& error, size_t bytes_transferred)
{
	if (!is_connected())
        return;

	if (error)
	{
		if (error != Asio::error::eof)
            netlog::info("on_read_some(): {}: read error: {}", EndpointToString(_remote_endpoint), error.message());
        
		close(error.message());
		return;
	}

	_last_rw_ticks = _ticks;
    ++_total_received_count;
    _total_received_size += bytes_transferred;

	std::deque<ReceivedItem> received_message;
	if (!split_and_process_message(_receiving_data, static_cast<int>(bytes_transferred), &received_message))
	{
        close("broken stream");
        return;
	}

	_receiving_data += bytes_transferred;
    _receiving_size -= bytes_transferred;

	if (_receiving_size == 0 && !reset_tran_buf())
	{
        close("out of memory");
        return;
	}

	atomic_comp_swap(&_receive_token, TOKEN_FREE, TOKEN_LOCK);

	// 继续接收下一条消息
	try_start_receive();

	// 逐条通知已接收的消息
	while (!is_closed() && !received_message.empty())
	{
        const ReceivedItem& item = received_message.front();
        on_received(item.message, item.meta_size, item.data_size);
        received_message.pop_front();
	}
}


void MessageStream::on_write_some(const Error_code& error, size_t bytes_transferred)
{

    if (!is_connected())
        return;

	if (error)
	{
        netlog::info("on_write_some(): {}: write error: {}", EndpointToString(_remote_endpoint), error.message());
        on_send_failed(error.message(), _sending_message);
        clear_sending_env();
        close(error.message());
        return;
	}
	
	_last_rw_ticks = _ticks;
    _sent_size += bytes_transferred;
    ++_total_sent_count;
    _total_sent_size += bytes_transferred;
    if (static_cast<int>(bytes_transferred) == _sending_size)
	{
		if (_sending_message->Next(reinterpret_cast<const void**>(&_sending_data), &_sending_size))
		{
            async_write_some(_sending_data, _sending_size);
		}
		else
		{
			// 检查消息是否全部发完
            netlog::check((_sent_size) == (_sending_message->ByteCount()), "_sent_size == _sending_message->ByteCount()");
			
			on_sent(_sending_message);
			
			atomic_comp_swap(&_send_token, TOKEN_FREE, TOKEN_LOCK);

			try_start_send();

			// 对于服务器，发送完成后触发接收以读取下一条消息
			if (_net_type == NET_TYPE::NT_SERVER)
                try_start_receive();
		}
	}
	else
	{
		// 检查是否只发送了部分数据
		netlog::check((static_cast<int>(bytes_transferred)) < (_sending_size), "static_cast<int>(bytes_transferred) < _sending_size");
		_sending_data += bytes_transferred;
        _sending_size -= bytes_transferred;
        async_write_some(_sending_data, _sending_size);
	}

}

void MessageStream::put_into_pending_queue(const ReadBufferPtr& message)
{
    std::lock_guard<std::mutex> _lock(_mutex);
    _pending_calls.push_back(PendingItem(message));
    ++_pending_message_count;
    _pending_data_size += message->TotalCount();
    _pending_buffer_size += message->TotalBlockSize();
}

void MessageStream::insert_into_pending_queue(const ReadBufferPtr& message)
{
    _swapped_calls.push_front(PendingItem(message));
    ++_swapped_message_count;
    _swapped_data_size += message->TotalCount();
    _swapped_buffer_size += message->TotalBlockSize();
}

bool MessageStream::get_from_pending_queue(ReadBufferPtr* message)
{
	if (_swapped_calls.empty())
	{
        std::lock_guard<std::mutex> _lock(_mutex);
		if (!_pending_calls.empty())
		{
			_swapped_calls.swap(_pending_calls);
			_swapped_message_count = _pending_message_count;
			_swapped_data_size = _pending_data_size;
			_swapped_buffer_size = _pending_buffer_size;
			_pending_message_count = 0;
			_pending_data_size = 0;
			_pending_buffer_size = 0;
		}
	}

	if (!_swapped_calls.empty())
	{
        *message = _swapped_calls.front().message;
        _swapped_calls.pop_front();
        --_swapped_message_count;
        _swapped_data_size -= (*message)->TotalCount();
        _swapped_buffer_size -= (*message)->TotalBlockSize();
        return true;
	}

	netlog::check((0) == (_swapped_message_count), "0 == _swapped_message_count");
    netlog::check((0) == (_swapped_data_size), "0 == _swapped_data_size");
    netlog::check((0) == (_swapped_buffer_size), "0 == _swapped_buffer_size");
    return false;
}

bool MessageStream::try_start_receive()
{
    if (_receive_token == TOKEN_LOCK)
        return false;

	// 如果读取配额令牌已经耗尽
	if (_read_quota_token <= 0)
        return false;  
	
	if (_net_type == NET_TYPE::NT_SERVER && pending_buffer_size() > max_pending_buffer_size())
        return false;		// 拒绝接收以防止缓冲区溢出
	
	bool started = false;
	if (is_connected() && atomic_comp_swap(&_receive_token, TOKEN_LOCK, TOKEN_FREE) == TOKEN_FREE)
	{
        netlog::check((_receiving_data != nullptr), "_receiving_data != nullptr");
        netlog::check((_receiving_size > 0), "_receiving_size > 0");
		if ((_read_quota_token = _flow_controller->acquire_read_quota(_receiving_size)) <= 0)	// 检查是否有读取配额
		{
			// 没有读取配额，释放令牌
            atomic_comp_swap(&_receive_token, TOKEN_FREE, TOKEN_LOCK);
		}
		else
		{
            async_read_some(_receiving_data, _receiving_size);
            started = true;
		}
	}
    return started;

}

bool MessageStream::try_start_send()
{
    if (_send_token == TOKEN_LOCK)
        return false;

	if (_write_quota_token <= 0)
        return false;

	bool started = false;
	while (is_connected() && atomic_comp_swap(&_send_token, TOKEN_LOCK, TOKEN_FREE) == TOKEN_FREE)
	{
		if (get_from_pending_queue(&_sending_message))
		{
			if (!on_sending(_sending_message))
			{
                on_send_failed("on_sending() return false", _sending_message);
                clear_sending_env();
                atomic_comp_swap(&_send_token, TOKEN_FREE, TOKEN_LOCK);
                break;
			}
			else if ((_write_quota_token = _flow_controller->acquire_write_quota(_sending_message->TotalCount())) <= 0)
			{
                insert_into_pending_queue(_sending_message);
                clear_sending_env();
                atomic_comp_swap(&_send_token, TOKEN_FREE, TOKEN_LOCK);
                break;
			}
			else
			{
                _sent_size = 0;
				bool ret = _sending_message->Next(reinterpret_cast<const void**>(&_sending_data), &_sending_size);
                netlog::check((ret), "ret");
                async_write_some(_sending_data, _sending_size);
                started = true;
                break;

			}

		}
		else
		{
			atomic_comp_swap(&_send_token, TOKEN_FREE, TOKEN_LOCK);
			// 队列已空：退出。新消息入队后由 async_send_message 的 post 重新拉起发送
			//（所有发送状态只在 IO 线程变更），不存在释放令牌后无人唤醒的竞态。
			break;
		}
	}

	return started;
}

bool MessageStream::split_and_process_message(char* data, int size, std::deque<ReceivedItem>* received_messages)
{
	while (size > 0)
	{
		if (!_receiving_header_identified)
		{
            int consumed = 0;
            int identify_result = identify_message_header(data, size, &consumed);
			if (identify_result > 0)
			{
                _receiving_header_identified = true;
				if (consumed == size && _receiving_header.message_size > 0)
				{
					// 消息为空，只有消息头
                    return true;
				}
				else
				{
					// 跳过消息头的大小，只处理元数据和数据
                    data += consumed;   // 移动指针，跳过已读取的数据
                    size -= consumed;   // 减少剩余数据大小
				}
			}
			else if (identify_result == 0)
			{
                return true;
			}
			else 
			{
                return false;	
			}
		}

		int64_t message_size = _receiving_header.message_size;
		if (message_size <= 0 || _received_message_size < 0 || _received_message_size > message_size)
		{
            return false;
		}
		if (_received_message_size + size < message_size)
		{
            _receiving_message->Append(BufferHandle(_tran_buf, size, data - _tran_buf));
            _received_message_size += size;
            return true;
        }

		int64_t consume_size = message_size - _received_message_size;
		if (consume_size <= 0 || consume_size > size)
		{
            return false;
		}
		if (consume_size > 0)
		{
            _receiving_message->Append(BufferHandle(_tran_buf, consume_size, data - _tran_buf));
		}
        received_messages->push_back(ReceivedItem(_receiving_message, _receiving_header.meta_size, _receiving_header.data_size));
        /* 处理下一条消息，重置接收环境 */
		reset_receiving_env();
        data += consume_size;
        size -= consume_size;

	}
    return true;
}


/**
 * 返回值：
 * return 1  消息头识别成功，_receiving_header已填充
 * return 0  数据不完整，未识别消息头，等待更多数据
 * return -1 消息头解析错误
 */
int MessageStream::identify_message_header(char* data, int size, int* consumed)
{
    int header_size = static_cast<int>(sizeof(_receiving_header));
    int copy_size   = std::min(size, header_size - _received_header_size);  // 复制一些消息头字节
    memcpy(reinterpret_cast<char*>(&_receiving_header) + _received_header_size, data, copy_size);

	_received_header_size += copy_size;
    *consumed = copy_size;

	if (_received_header_size < header_size)	// 消息头未完整
    {
		return 0;
    }
	else
	{
		const char* reason = nullptr;
		if (!ValidateMessageHeader(_receiving_header, &reason))
		{
            netlog::info("identify_message_header(): {}: invalid header ({}): magic={:#x}, meta_size={}, data_size={}, message_size={}",
                        EndpointToString(_remote_endpoint), reason ? reason : "unknown", _receiving_header.magic_str_value,
                        _receiving_header.meta_size, _receiving_header.data_size, _receiving_header.message_size);
            return -1;
		}
        return 1;
	}
}

void MessageStream::clear_sending_env()
{
	_sending_message.reset();
	_sent_size = 0;
    _sending_data = nullptr;
	_sending_size = 0;
}

void MessageStream::reset_receiving_env()
{
	_receiving_message.reset(new ReadBuffer());
	_received_message_size = 0;
	_received_header_size = 0;
	_receiving_header_identified = false;
}

bool MessageStream::reset_tran_buf()
{
	if (_tran_buf != nullptr)
	{
        TranBufPool::free(_tran_buf);   // 释放旧缓冲区并分配新缓冲区
        _tran_buf = nullptr;
	}
	
	_tran_buf = reinterpret_cast<char*>(TranBufPool::malloc(_read_buffer_base_block_factor));
	if (_tran_buf == nullptr)
	{
        netlog::info("reset_tran_buf(): {}: malloc buffer failed: out of memory", EndpointToString(_remote_endpoint));
        return false;
	}
	
	_receiving_data = reinterpret_cast<char*>(_tran_buf);
    _receiving_size = TranBufPool::capacity(_tran_buf);
    return true;

}



}
