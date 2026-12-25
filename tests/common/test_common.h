#pragma once
// ============================================================================
// tests/common/test_common.h — 测试公共基础
//
// 约定：
//   1. 任何测试文件必须先包含本头（Catch2 优先），再包含项目头文件；
//      避免 Catch2 的 CHECK 宏与 log.h 中的 CHECK 冲突。
//   2. 所有测试不依赖 App / Lua / 外部中间件，进程内自包含。
// ============================================================================

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

// Catch2 定义了 CHECK 宏，与项目 log.h 中的 CHECK 冲突。
#ifdef CHECK
#undef CHECK
#endif

#include "define/define.h"
#include "network/message_stream/message_header.h"
#include "network/io/message_meta.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace testutil
{

// ── 时间 / 等待 ──────────────────────────────────────────────────────────

using Clock = std::chrono::steady_clock;

inline int64_t ElapsedMs(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

/// 轮询等待谓词成立，超时返回 false。
template <typename Pred>
inline bool WaitUntil(Pred&& pred, int timeout_ms = 5000, int sleep_ms = 2)
{
    auto start = Clock::now();
    while (!pred())
    {
        if (ElapsedMs(start) >= timeout_ms)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
    return true;
}

// ── 随机数据 ─────────────────────────────────────────────────────────────

inline uint32_t NextRand(uint32_t& state)
{
    state = state * 1664525u + 1013904223u;
    return state;
}

/// 线性同余伪随机字节串（可复现）。
inline std::string RandomBytes(size_t n, uint32_t seed = 0x12345678u)
{
    std::string out(n, '\0');
    for (size_t i = 0; i < n; ++i)
    {
        seed = NextRand(seed);
        out[i] = static_cast<char>((seed >> 24) & 0xFF);
    }
    return out;
}

/// 可打印、易识别的重复模式（压缩基准用）。
inline std::string PatternBytes(size_t n)
{
    std::string out(n, '\0');
    for (size_t i = 0; i < n; ++i)
        out[i] = static_cast<char>('a' + (i % 26));
    return out;
}

// ── 路径 ─────────────────────────────────────────────────────────────────

/// 项目根目录（以 __FILE__ 为基准：tests/common/test_common.h → 上三级）。
inline std::filesystem::path ProjectRoot()
{
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
}

// ── 协议报文构造 ─────────────────────────────────────────────────────────

inline gb::MessageHeader MakeHeader(int32_t meta_size, int64_t data_size, int64_t message_size)
{
    gb::MessageHeader h;
    h.meta_size    = meta_size;
    h.data_size    = data_size;
    h.message_size = message_size;
    return h;
}

inline gb::MessageHeader ValidHeader(int32_t meta_size, int64_t data_size)
{
    return MakeHeader(meta_size, data_size, static_cast<int64_t>(meta_size) + data_size);
}

inline std::string MakeMetaBytes(const gb::Meta& meta)
{
    return std::string(reinterpret_cast<const char*>(&meta), sizeof(gb::Meta));
}

/// 构造一个完整帧：header + meta(可选) + payload。
inline std::string BuildFrame(const gb::Meta* meta, const std::string& payload)
{
    const int32_t meta_size = meta ? static_cast<int32_t>(sizeof(gb::Meta)) : 0;
    gb::MessageHeader header = ValidHeader(meta_size, static_cast<int64_t>(payload.size()));

    std::string frame;
    frame.reserve(sizeof(header) + meta_size + payload.size());
    frame.append(reinterpret_cast<const char*>(&header), sizeof(header));
    if (meta)
        frame.append(reinterpret_cast<const char*>(meta), sizeof(gb::Meta));
    frame.append(payload);
    return frame;
}

inline std::string BuildRawFrame(const gb::MessageHeader& header, const std::string& body)
{
    std::string frame;
    frame.reserve(sizeof(header) + body.size());
    frame.append(reinterpret_cast<const char*>(&header), sizeof(header));
    frame.append(body);
    return frame;
}

// ── 端口探测 ─────────────────────────────────────────────────────────────

/// 向内核申请一个临时空闲 TCP 端口（先 bind 到 0 再释放）。
inline uint16_t ProbeFreeTcpPort()
{
    Asio::io_context io;
    Asio::ip::tcp::acceptor acceptor(io);
    Asio::error_code ec;
    Asio::ip::tcp::endpoint ep(Asio::ip::make_address("127.0.0.1"), 0);
    acceptor.open(ep.protocol(), ec);
    if (ec)
        return 0;
    acceptor.set_option(Asio::socket_base::reuse_address(true), ec);
    acceptor.bind(ep, ec);
    if (ec)
        return 0;
    const uint16_t port = acceptor.local_endpoint(ec).port();
    acceptor.close(ec);
    return port;
}

// ── 原始 TCP 客户端（不经过 MessageStream，用于精确控制分片/合并） ────────

class RawTcpClient
{
public:
    RawTcpClient() : socket_(io_) {}

    bool Connect(uint16_t port)
    {
        Asio::error_code ec;
        socket_.connect(Asio::ip::tcp::endpoint(Asio::ip::make_address("127.0.0.1"), port), ec);
        return !ec && socket_.is_open();
    }

    bool SendAll(const std::string& data)
    {
        Asio::error_code ec;
        Asio::write(socket_, Asio::buffer(data), ec);
        return !ec;
    }

    /// 逐字节发送（验证服务端增量解析）。
    bool SendBytesSlowly(const std::string& data, int delay_ms = 0)
    {
        for (char c : data)
        {
            Asio::error_code ec;
            Asio::write(socket_, Asio::buffer(&c, 1), ec);
            if (ec)
                return false;
            if (delay_ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        return true;
    }

    /// 阻塞读取恰好 n 字节。
    bool RecvExact(std::string& out, size_t n)
    {
        Asio::error_code ec;
        socket_.non_blocking(false, ec);
        out.resize(n);
        size_t got = 0;
        while (got < n)
        {
            ec.clear();
            const size_t r = socket_.read_some(Asio::buffer(out.data() + got, n - got), ec);
            if (ec)
                return false;
            got += r;
        }
        return true;
    }

    /// 非阻塞轮询：在超时内服务端是否关闭了连接。
    bool WaitClosed(int timeout_ms)
    {
        Asio::error_code ec;
        socket_.non_blocking(true, ec);
        if (ec)
            return true;

        auto start = Clock::now();
        char buf[4096];
        while (ElapsedMs(start) < timeout_ms)
        {
            ec.clear();
            (void)socket_.read_some(Asio::buffer(buf), ec);
            if (ec)
            {
                if (ec == Asio::error::would_block || ec == Asio::error::try_again)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                // EOF / connection reset / broken pipe ... 均视为对端已断开
                return true;
            }
        }
        return false;
    }

    void Close()
    {
        Asio::error_code ec;
        socket_.close(ec);
    }

private:
    Asio::io_context      io_;
    Asio::ip::tcp::socket socket_;
};

} // namespace testutil
