#include "gb_base_prelude.h"
import gb.base.buffer;

#pragma once
// ============================================================================
// tests/common/loopback_server.h — 进程内回环 TCP 测试服务器
//
// 基于真实的 Server / Listener / Session 栈，监听 127.0.0.1 随机端口：
//   - 记录 accept / close / 收到消息的统计与原始负载
//   - echo=true 时原样回发（保留 Meta），供宏基准与端到端测试使用
// ============================================================================

#include "common/test_common.h"

#include "network/io/message_meta.h"
#include "network/io/server.h"
#include "network/io/session.h"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace testutil
{

class LoopbackServer
{
public:
    explicit LoopbackServer(size_t io_threads = 2, bool echo = true)
        : server_(MakeOptions(io_threads)), echo_(echo)
    {
        server_.SetConnnectCallBack([this](const gb::SessionPtr&) {
            ++accept_count;
        });

        server_.SetCloseCallBack([this](const gb::SessionPtr&) {
            ++close_count;
        });

        server_.SetReceivedCallBack([this](const gb::SessionPtr& session,
                                           const gb::ReadBufferPtr& buffer,
                                           int meta_size,
                                           int64_t data_size) {
            std::string all = buffer->ToString();
            if (meta_size < 0 || data_size < 0
                || static_cast<size_t>(meta_size) + static_cast<size_t>(data_size) > all.size())
            {
                ++malformed_count;
                return;
            }

            std::string payload =
                all.substr(static_cast<size_t>(meta_size), static_cast<size_t>(data_size));

            {
                std::lock_guard<std::mutex> lk(mtx_);
                payloads_.push_back(payload);
                meta_sizes_.push_back(meta_size);
            }
            ++received_count;

            if (echo_)
            {
                gb::Meta meta{};
                if (meta_size >= static_cast<int>(sizeof(gb::Meta)))
                    std::memcpy(&meta, all.data(), sizeof(gb::Meta));
                session->Send(&meta, payload.data(), payload.size());
            }
        });
    }

    ~LoopbackServer()
    {
        Stop();
    }

    LoopbackServer(const LoopbackServer&) = delete;
    LoopbackServer& operator=(const LoopbackServer&) = delete;

    /// 申请随机端口并启动监听，失败自动换端口重试。
    bool Start()
    {
        for (int attempt = 0; attempt < 5; ++attempt)
        {
            port = ProbeFreeTcpPort();
            if (port == 0)
                continue;
            if (server_.Start("127.0.0.1:" + std::to_string(port)))
                return true;
        }
        return false;
    }

    void Stop()
    {
        server_.Stop();
    }

    std::vector<std::string> Payloads() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return payloads_;
    }

    std::vector<int> MetaSizes() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return meta_sizes_;
    }

    std::string LastPayload() const
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return payloads_.empty() ? std::string() : payloads_.back();
    }

private:
    static gb::ServerOptions MakeOptions(size_t io_threads)
    {
        gb::ServerOptions options;
        options.transport_type       = gb::TRANSPORT_TYPE::TCP;
        options.io_service_pool_size = io_threads;
        options.keep_alive_time      = -1;
        options.max_throughput_in    = -1;
        options.max_throughput_out   = -1;
        options.max_pending_buffer_size = 100;
        return options;
    }

public:
    uint16_t             port = 0;
    std::atomic<int>     accept_count{0};
    std::atomic<int>     close_count{0};
    std::atomic<int>     received_count{0};
    std::atomic<int>     malformed_count{0};

private:
    bool                   echo_;
    gb::Server             server_;
    mutable std::mutex     mtx_;
    std::vector<std::string> payloads_;
    std::vector<int>         meta_sizes_;
};

} // namespace testutil
