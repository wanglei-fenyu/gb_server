#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstring>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <optional>
#include <unordered_map>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <climits>
#include <iostream>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <ikcp.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <chrono>
#include <cstdint>
#include <cstddef>

import gb.base.buffer;
import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/unit/network/framing_test.cpp — 真实 TCP 栈端到端帧解析测试
//
// 使用 LoopbackServer（真实 Server/Listener/Session 栈）与 RawTcpClient
// 验证：合法帧投递、分片重组、粘包、畸形断链、半帧断开、并发连接。
// ============================================================================


using namespace testutil;

namespace
{

gb::Meta MakeSimpleMeta(uint32_t type = 1001)
{
    gb::Meta m{};
    m.mode = gb::MsgMode::Msg;
    m.type = type;
    m.user_unique_id = 42;
    return m;
}

} // namespace

TEST_CASE("framing: 合法帧端到端投递", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());
    REQUIRE(server.port != 0);

    RawTcpClient client;
    REQUIRE(client.Connect(server.port));

    const gb::Meta meta = MakeSimpleMeta();
    const std::string payload = "hello-frame-e2e";
    REQUIRE(client.SendAll(BuildFrame(&meta, payload)));

    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 1; }, 3000));
    REQUIRE(server.LastPayload() == payload);
    REQUIRE(server.MetaSizes().back() == static_cast<int>(sizeof(gb::Meta)));
    REQUIRE(server.malformed_count.load() == 0);
    REQUIRE(server.close_count.load() == 0);

    client.Close();
    REQUIRE(WaitUntil([&]() { return server.close_count.load() == 1; }, 3000));
    server.Stop();
}

TEST_CASE("framing: 分片发送可正确重组", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());

    RawTcpClient client;
    REQUIRE(client.Connect(server.port));

    const gb::Meta meta = MakeSimpleMeta();
    const std::string payload = "split-frame-payload-0123456789";
    const std::string frame = BuildFrame(&meta, payload);

    // 切成多段、间隔发送，模拟 TCP 拆包
    const size_t cuts[] = {0, 1, 5, 24, 30, 40, frame.size()};
    for (size_t i = 0; i + 1 < sizeof(cuts) / sizeof(cuts[0]); ++i)
    {
        const std::string part = frame.substr(cuts[i], cuts[i + 1] - cuts[i]);
        REQUIRE(client.SendAll(part));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 1; }, 3000));
    REQUIRE(server.LastPayload() == payload);
    REQUIRE(server.malformed_count.load() == 0);
    client.Close();
}

TEST_CASE("framing: Meta 跨读块拆分仍可正确解析", "[unit][framing]")
{
    gb::Meta meta = MakeSimpleMeta(3001);
    meta.sequence = 123456789;
    const std::string meta_bytes(reinterpret_cast<const char*>(&meta), sizeof(meta));
    const std::string body = "body-after-meta";
    const std::string all = meta_bytes + body;

    // 模拟 TCP 读边界把 30 字节 Meta 切成 1 / 6 / 5 / 17 字节的多个块。
    // BufferHandle 必须指向 TranBufPool 分配的块：ReadBuffer::Append 会按块布局
    // 在数据前写引用计数，直接指向 std::string 缓冲会越界写堆（mimalloc 会中止）。
    const size_t cuts[] = {0, 1, 7, 12, 29, meta_bytes.size(), all.size()};
    gb::ReadBuffer buf;
    for (size_t i = 0; i + 1 < sizeof(cuts) / sizeof(cuts[0]); ++i)
    {
        const size_t len = cuts[i + 1] - cuts[i];
        size_t factor = 0;
        while ((gb::kTranBufBlockBaseSize << factor) - sizeof(int) * 2 < len)
            ++factor;
        void* block = gb::TranBufPool::malloc(static_cast<int>(factor));
        REQUIRE(block != nullptr);
        std::memcpy(block, all.data() + cuts[i], len);
        buf.Append(gb::BufferHandle(static_cast<char*>(block), static_cast<int>(len), 0));
        gb::TranBufPool::free(block); // 释放初始引用，Append 已持有
    }

    gb::Meta out{};
    REQUIRE(gb::ReadMeta(&buf, out, sizeof(gb::Meta)));
    REQUIRE(out.mode == meta.mode);
    REQUIRE(out.user_unique_id == meta.user_unique_id);
    REQUIRE(out.type == meta.type);
    REQUIRE(out.sequence == meta.sequence);
    std::string rest;
    const void* data = nullptr;
    int         size = 0;
    while (buf.Next(&data, &size))
        rest.append(static_cast<const char*>(data), static_cast<size_t>(size));
    REQUIRE(rest == body);
}

TEST_CASE("framing: 粘包多帧按顺序投递", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());

    RawTcpClient client;
    REQUIRE(client.Connect(server.port));

    const gb::Meta meta = MakeSimpleMeta();
    std::string batch;
    for (int i = 0; i < 5; ++i)
        batch += BuildFrame(&meta, "msg-" + std::to_string(i));

    REQUIRE(client.SendAll(batch));

    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 5; }, 3000));
    const auto payloads = server.Payloads();
    REQUIRE(payloads.size() == 5);
    for (int i = 0; i < 5; ++i)
        REQUIRE(payloads[i] == "msg-" + std::to_string(i));

    client.Close();
}

TEST_CASE("framing: 传输层纯数据帧（meta_size=0）可达服务端", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());

    RawTcpClient client;
    REQUIRE(client.Connect(server.port));

    const std::string payload = "raw-data-without-meta";
    const std::string frame = BuildRawFrame(ValidHeader(0, static_cast<int64_t>(payload.size())), payload);
    REQUIRE(client.SendAll(frame));

    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 1; }, 3000));
    REQUIRE(server.LastPayload() == payload);
    REQUIRE(server.MetaSizes().back() == 0);
    client.Close();
}

TEST_CASE("framing: 畸形帧导致连接被关闭且服务存活", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());

    struct BadCase
    {
        const char* name;
        std::string frame;
    };

    std::vector<BadCase> cases;

    {
        auto h = ValidHeader(0, 0);
        h.magic_str_value = 0xDEADBEEF;
        cases.push_back({"bad_magic", BuildRawFrame(h, "")});
    }
    {
        auto h = gb::MessageHeader{};
        h.meta_size = 24;
        h.data_size = 0;
        h.message_size = -24; // 负数
        cases.push_back({"negative_message_size", BuildRawFrame(h, "xxxx")});
    }
    {
        auto h = gb::MessageHeader{};
        h.meta_size = 24;
        h.data_size = 0;
        h.message_size = 0; // 零长度
        cases.push_back({"zero_message_size", BuildRawFrame(h, "")});
    }
    {
        auto h = gb::MessageHeader{};
        h.meta_size = 4096; // 超过 meta 上限
        h.data_size = 0;
        h.message_size = 4096;
        cases.push_back({"oversized_meta", BuildRawFrame(h, std::string(100, '\0'))});
    }
    {
        auto h = ValidHeader(24, 10);
        h.message_size = 999; // 与 meta+data 不一致
        cases.push_back({"size_mismatch", BuildRawFrame(h, std::string(64, '\0'))});
    }

    for (const auto& c : cases)
    {
        INFO("case: " << c.name);
        RawTcpClient client;
        REQUIRE(client.Connect(server.port));
        REQUIRE(client.SendAll(c.frame));
        REQUIRE(client.WaitClosed(3000));
        client.Close();
    }

    REQUIRE(server.malformed_count.load() == 0); // 在帧头阶段就被拦截，不会到达回调

    // 服务仍能接受新连接并正常处理合法帧
    RawTcpClient good;
    REQUIRE(good.Connect(server.port));
    const gb::Meta meta = MakeSimpleMeta();
    REQUIRE(good.SendAll(BuildFrame(&meta, "still-alive")));
    REQUIRE(WaitUntil([&]() { return server.received_count.load() >= 1; }, 3000));
    REQUIRE(server.LastPayload() == "still-alive");
    good.Close();
}

TEST_CASE("framing: 半帧后客户端断开不影响服务", "[unit][framing]")
{
    LoopbackServer server(2, false);
    REQUIRE(server.Start());

    {
        RawTcpClient client;
        REQUIRE(client.Connect(server.port));
        auto h = ValidHeader(sizeof(gb::Meta), 1000);
        std::string frame = BuildRawFrame(h, std::string(10, 'x'));
        REQUIRE(client.SendAll(frame));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        client.Close();
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(server.malformed_count.load() == 0);
    REQUIRE(server.received_count.load() == 0);

    RawTcpClient good;
    REQUIRE(good.Connect(server.port));
    const gb::Meta meta = MakeSimpleMeta();
    REQUIRE(good.SendAll(BuildFrame(&meta, "recovered")));
    REQUIRE(WaitUntil([&]() { return server.received_count.load() == 1; }, 3000));
    REQUIRE(server.LastPayload() == "recovered");
    good.Close();
}

TEST_CASE("framing: 多客户端并发收发", "[unit][framing]")
{
    LoopbackServer server(4, false);
    REQUIRE(server.Start());

    constexpr int kClients = 8;
    constexpr int kPerClient = 5;
    std::atomic<int> connected{0};

    std::vector<std::thread> threads;
    for (int c = 0; c < kClients; ++c)
    {
        threads.emplace_back([&, c]() {
            RawTcpClient client;
            if (!client.Connect(server.port))
                return;
            connected.fetch_add(1);
            const gb::Meta meta = MakeSimpleMeta(static_cast<uint32_t>(2000 + c));
            for (int i = 0; i < kPerClient; ++i)
            {
                const std::string payload = "c" + std::to_string(c) + "-i" + std::to_string(i);
                if (!client.SendAll(BuildFrame(&meta, payload)))
                    return;
            }
            // 等所有回包处理完成后再关闭（由服务端记录）
            WaitUntil([&]() { return server.received_count.load() >= kClients * kPerClient; }, 3000);
            client.Close();
        });
    }

    for (auto& t : threads)
        t.join();

    REQUIRE(connected.load() == kClients);
    REQUIRE(server.received_count.load() == kClients * kPerClient);
    REQUIRE(server.malformed_count.load() == 0);
}
