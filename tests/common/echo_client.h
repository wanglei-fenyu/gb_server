#include "gb_base_prelude.h"
import gb.base.buffer;

#pragma once
#include "network/asio_def.h"
// ============================================================================
// tests/common/echo_client.h — 基于真实 MessageStream 的 TCP 测试客户端
//
// 使用与业务客户端一致的 TCP 传输 + 帧解析/发送逻辑，用于：
//   - 宏基准：回显延迟、吞吐、连接抖动
//   - 帧测试：分片/合并/畸形包（也可用 RawTcpClient 精确控制字节流）
// ============================================================================

#include "common/test_common.h"

#include "network/io/message_meta.h"
#include "network/message_stream/message_stream.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace testutil
{

class EchoClient : public gb::MessageStream
{
public:
    EchoClient(gb::IoService& ios, const gb::Endpoint& ep)
        : gb::MessageStream(gb::NET_TYPE::NT_CLIENT, ios, ep, gb::TRANSPORT_TYPE::TCP)
    {
    }

    std::atomic<bool>    connected{false};
    std::atomic<bool>    closed{false};
    std::atomic<int>     failed_sends{0};
    std::atomic<int64_t> received_count{0};
    std::atomic<int64_t> received_bytes{0};
    std::atomic<int64_t> mismatch_count{0};

    /// 非空时逐条校验回显内容（单条在途场景使用）。
    std::string expected_payload;

    /// 每条回显到达时在客户端 IO 线程回调（可继续发送以实现流水线）。
    std::function<void(const std::string&)> on_echo;

    /// 收包异常（meta 越界等）。
    std::atomic<int> bad_frames{0};

    void SendPayload(const gb::Meta& meta, const std::string& payload)
    {
        gb::MessageHeader header;
        header.meta_size    = static_cast<int32_t>(sizeof(gb::Meta));
        header.data_size    = static_cast<int64_t>(payload.size());
        header.message_size = header.meta_size + header.data_size;

        gb::WriteBuffer write_buffer;
        const int64_t   header_pos = write_buffer.Reserve(sizeof(header));
        write_buffer.Append(reinterpret_cast<const char*>(&meta), sizeof(meta));
        if (!payload.empty())
            write_buffer.Append(payload.data(), static_cast<int>(payload.size()));
        write_buffer.SetData(header_pos, reinterpret_cast<const char*>(&header), sizeof(header));

        auto read_buffer = std::make_shared<gb::ReadBuffer>();
        write_buffer.SwapOut(read_buffer.get());
        async_send_message(read_buffer);
    }

    void Shutdown(const std::string& reason = "test done")
    {
        close(reason);
    }

protected:
    bool on_sending(const gb::ReadBufferPtr&) override
    {
        return true;
    }

    void on_sent(const gb::ReadBufferPtr&) override
    {
    }

    void on_send_failed(std::string_view, const gb::ReadBufferPtr&) override
    {
        ++failed_sends;
    }

    void on_received(const gb::ReadBufferPtr& message, int meta_size, int64_t data_size) override
    {
        std::string all = message->ToString();
        if (meta_size < 0 || data_size < 0
            || static_cast<size_t>(meta_size) + static_cast<size_t>(data_size) > all.size())
        {
            ++bad_frames;
            return;
        }

        std::string payload =
            all.substr(static_cast<size_t>(meta_size), static_cast<size_t>(data_size));

        ++received_count;
        received_bytes += data_size;

        if (!expected_payload.empty() && payload != expected_payload)
            ++mismatch_count;

        auto cb = on_echo; // 拷贝一份，避免回调内修改成员导致数据竞争
        if (cb)
            cb(payload);

        // 与 KCP 测试保持一致的读链续拉模式
        trigger_receive();
    }

    bool on_connected() override
    {
        connected = true;
        return gb::MessageStream::on_connected();
    }

    void on_closed() override
    {
        closed = true;
    }
};

using EchoClientPtr = std::shared_ptr<EchoClient>;

/// 客户端运行环境：独立 io_context + 线程 + work guard。
struct ClientRuntime
{
    gb::IoService                                                  io;
    std::shared_ptr<Asio::executor_work_guard<gb::IoService::executor_type>> guard;
    std::thread                                                    thread;

    ClientRuntime() : guard(Asio::make_work_guard(io)), thread([this]() { io.run(); }) {}

    ~ClientRuntime()
    {
        guard.reset();
        io.stop();
        if (thread.joinable())
            thread.join();
    }

    ClientRuntime(const ClientRuntime&) = delete;
    ClientRuntime& operator=(const ClientRuntime&) = delete;
};

} // namespace testutil
