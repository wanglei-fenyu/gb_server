#include <spdlog/spdlog.h>
#include <source_location>
#include <string_view>
#include <type_traits>
#include <string.h>
#include <map>
#include <unordered_map>
#include <iostream>
#include <cmath>
#include <iomanip>
#include <istream>
#include <sstream>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <openssl/sha.h>
#include <glaze/glaze.hpp>
#include <limits>
#include <unordered_set>
#include <regex>
#include <algorithm>
#include <openssl/ssl.h>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <coroutine>
#include <optional>
#include <random>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <asio/ssl.hpp>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <climits>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <deque>
#include <tuple>
#include <array>
#include <concurrentqueue.h>
#include <async_simple/Executor.h>
#include <set>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cassert>
#include <shared_mutex>
#include <math.h>
#include <list>
#include <system_error>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <spdlog/sinks/base_sink.h>
#include <atomic>
#include <cstdio>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <chrono>
#include <memory>
#include <functional>
#include <cstdint>
#include <cstddef>

import gb.base.log;
import gb.base.trace;
import gb.net.base;
import gb.net.http;
import gb.runtime.http;
import gb.test.common;

// ============================================================================
// tests/unit/observability/trace_test.cpp — trace_id 上下文、日志前缀与传播单元测试
//
// 覆盖：
//   - Generate / IsValid / NormalizeOrGenerate（格式、长度、非法字符与注入字符过滤）
//   - ScopedTrace 作用域嵌套与恢复
//   - WrapCallback 跨线程/异步边界保留 trace 上下文（空回调保持为空）
//   - LOG_* 宏在有/无 trace 上下文时的消息前缀
//   - 真实回环 HTTP：请求头 X-Trace-Id 归一化、handler 上下文、响应头回写、
//     缺省自动生成、非法输入忽略；HTTP Client 自动附带当前 trace_id
// ============================================================================




using namespace testutil;

namespace
{

std::string ToLower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ResponseComplete(const std::string& buffer)
{
    const auto head_end = buffer.find("\r\n\r\n");
    if (head_end == std::string::npos)
        return false;
    const std::string lower = ToLower(buffer.substr(0, head_end));
    const auto        pos   = lower.find("content-length:");
    if (pos == std::string::npos)
        return false;
    const auto        line_end = lower.find("\r\n", pos);
    const std::string len_str  = lower.substr(
        pos + 15, line_end == std::string::npos ? std::string::npos : line_end - (pos + 15));
    const std::size_t content_len =
        static_cast<std::size_t>(std::strtoull(len_str.c_str(), nullptr, 10));
    return buffer.size() >= head_end + 4 + content_len;
}

struct RawResponse
{
    int         status = 0;
    std::string head;
    std::string body;
};

/// 最小原始 HTTP 客户端：可附加自定义请求头，返回原始响应头与 body（仅本机测试）。
RawResponse RawGet(uint16_t port, const std::string& path, const std::string& trace_header = {})
{
    std::string raw = "GET " + path + " HTTP/1.1\r\n";
    raw += "Host: 127.0.0.1\r\n";
    raw += "Connection: close\r\n";
    if (!trace_header.empty())
        raw += "X-Trace-Id: " + trace_header + "\r\n";
    raw += "\r\n";

    std::string buffer;
    const auto  deadline = Clock::now() + std::chrono::seconds(5);
    Asio::io_context io;
    while (buffer.empty() && Clock::now() < deadline)
    {
        Asio::ip::tcp::socket sock(io);
        Asio::error_code      ec;
        sock.connect(Asio::ip::tcp::endpoint(Asio::ip::make_address("127.0.0.1"), port), ec);
        if (ec)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        Asio::write(sock, Asio::buffer(raw), ec);
        char chunk[4096];
        while (true)
        {
            const std::size_t n = sock.read_some(Asio::buffer(chunk), ec);
            if (ec || n == 0)
                break;
            buffer.append(chunk, n);
            if (ResponseComplete(buffer))
                break;
        }
        sock.close(ec);
        break;
    }

    RawResponse resp;
    const auto  sep = buffer.find("\r\n\r\n");
    if (sep == std::string::npos)
        return resp;
    resp.head = buffer.substr(0, sep);
    resp.body = buffer.substr(sep + 4);
    std::sscanf(resp.head.c_str(), "HTTP/%*d.%*d %d", &resp.status);
    return resp;
}

/// 从原始响应头中取指定头的值（大小写不敏感）；不存在返回空串。
std::string HeaderValue(const std::string& head, const std::string& name)
{
    const std::string lower_head = ToLower(head);
    const std::string lower_name = ToLower(name) + ":";
    std::size_t pos = 0;
    while (true)
    {
        pos = lower_head.find(lower_name, pos);
        if (pos == std::string::npos)
            return {};
        if (pos == 0 || lower_head[pos - 1] == '\n')
        {
            const auto line_end = lower_head.find("\r\n", pos);
            auto       value = lower_head.substr(
                pos + lower_name.size(),
                line_end == std::string::npos ? std::string::npos : line_end - (pos + lower_name.size()));
            const auto start = value.find_first_not_of(" \t");
            if (start == std::string::npos)
                return {};
            return value.substr(start);
        }
        pos = lower_name.size() + pos;
    }
}

/// 捕获格式化后日志消息的测试 sink。
class CaptureSink : public spdlog::sinks::base_sink<std::mutex>
{
public:
    std::string captured;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override
    {
        // pattern_formatter 末尾自带换行，直接追加即可
        spdlog::memory_buf_t buf;
        formatter_->format(msg, buf);
        captured.append(buf.data(), buf.size());
    }
    void flush_() override {}
};

} // namespace

TEST_CASE("trace: 生成、校验与归一化", "[unit][trace]")
{
    const std::string a = gb::trace::Generate();
    const std::string b = gb::trace::Generate();
    REQUIRE(a.size() == gb::trace::kTraceIdLength);
    REQUIRE(gb::trace::IsValid(a));
    REQUIRE(gb::trace::IsValid(b));
    REQUIRE(a != b);

    // 合法输入：原样返回（大写归一化为小写）
    REQUIRE(gb::trace::NormalizeOrGenerate(a) == a);
    REQUIRE(gb::trace::NormalizeOrGenerate("0123456789ABCDEF") == "0123456789abcdef");
    REQUIRE(gb::trace::NormalizeOrGenerate("0123456789abcdef0123456789abcdef") ==
            "0123456789abcdef0123456789abcdef");

    // 非法输入：空、过短、过长、非 hex、含空白/换行（防日志/头注入）→ 重新生成
    const std::vector<std::string> bad_inputs = {
        std::string(),
        "abc",
        "0123456789abcde", // 15 字符
        "0123456789abcdef0123456789abcdef0", // 33 字符
        "zzzzzzzzzzzzzzzz",
        "0123456789abcdef\r\nX-Evil: 1",
        "0123456789abcdef 0123456789abcdef",
    };
    for (const std::string& bad : bad_inputs)
    {
        REQUIRE_FALSE(gb::trace::IsValid(bad));
        const std::string normalized = gb::trace::NormalizeOrGenerate(bad);
        REQUIRE(gb::trace::IsValid(normalized));
        REQUIRE(normalized != bad);
    }
}

TEST_CASE("trace: ScopedTrace 设置与嵌套恢复", "[unit][trace]")
{
    gb::trace::Clear();
    REQUIRE(gb::trace::Current().empty());
    REQUIRE_FALSE(gb::trace::HasCurrent());

    const std::string id1 = "11111111111111111111111111111111";
    const std::string id2 = "22222222222222222222222222222222";

    {
        gb::trace::ScopedTrace outer(id1);
        REQUIRE(gb::trace::Current() == id1);
        REQUIRE(gb::trace::HasCurrent());

        {
            gb::trace::ScopedTrace inner(id2);
            REQUIRE(gb::trace::Current() == id2);
        }
        REQUIRE(gb::trace::Current() == id1);
    }
    REQUIRE(gb::trace::Current().empty());

    // SetCurrent 与 Clear
    gb::trace::SetCurrent(id1);
    REQUIRE(gb::trace::Current() == id1);
    gb::trace::Clear();
    REQUIRE(gb::trace::Current().empty());
}

TEST_CASE("trace: WrapCallback 跨线程保留上下文", "[unit][trace]")
{
    const std::string id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    SECTION("同步调用：提交时捕获，执行时还原，调用后恢复")
    {
        gb::trace::Clear();
        std::string observed;
        std::function<void()> cb = [&observed]() { observed = gb::trace::Current(); };

        {
            gb::trace::ScopedTrace guard(id);
            auto wrapped = gb::trace::WrapCallback(cb);
            wrapped();
        }
        REQUIRE(observed == id);
        REQUIRE(gb::trace::Current().empty());
    }

    SECTION("跨线程执行：目标线程用完即清理，不污染后续任务")
    {
        gb::trace::Clear();
        std::string observed_first;
        std::string observed_second;
        std::function<void()> cb = [&observed_first]() { observed_first = gb::trace::Current(); };

        {
            gb::trace::ScopedTrace guard(id);
            auto wrapped = gb::trace::WrapCallback(cb);

            std::string second_before;
            std::string second_after;
            std::thread th([&]() {
                REQUIRE(gb::trace::Current().empty());
                wrapped();
                second_before = gb::trace::Current();
                std::function<void()> cb2 = [&]() { observed_second = gb::trace::Current(); };
                cb2(); // 未包装：当前线程应无上下文
                second_after = gb::trace::Current();
            });
            th.join();
            REQUIRE(observed_first == id);
            REQUIRE(second_before.empty());
            REQUIRE(second_after.empty());
            REQUIRE(observed_second.empty());
        }
        REQUIRE(gb::trace::Current().empty());
    }

    SECTION("空 std::function 保持为空，避免误调用")
    {
        std::function<void()> empty;
        auto wrapped_empty = gb::trace::WrapCallback(std::move(empty));
        REQUIRE_FALSE(static_cast<bool>(wrapped_empty));
    }
}

TEST_CASE("trace: LOG_* 自动附带 tid 前缀", "[unit][trace]")
{
    auto previous = spdlog::get(gb::log::kLoggerName);
    if (previous)
        spdlog::drop(gb::log::kLoggerName);

    auto sink = std::make_shared<CaptureSink>();
    auto logger = std::make_shared<spdlog::logger>(gb::log::kLoggerName, sink);
    logger->set_pattern("%v");
    logger->set_level(spdlog::level::trace);
    spdlog::register_logger(logger);

    gb::trace::Clear();
    gb::log::Info(std::source_location::current(), "hello {}", 42);
    REQUIRE(sink->captured.find("hello 42") != std::string::npos);
    REQUIRE(sink->captured.find("tid=") == std::string::npos);

    const std::string id = "0123456789abcdef0123456789abcdef";
    sink->captured.clear();
    {
        gb::trace::ScopedTrace guard(id);
        gb::log::Warn(std::source_location::current(), "warn {}", "msg");
        gb::log::Error(std::source_location::current(), "error {}", 7);
    }
    REQUIRE(sink->captured.find("tid=0123456789abcdef0123456789abcdef| warn msg") !=
            std::string::npos);
    REQUIRE(sink->captured.find("tid=0123456789abcdef0123456789abcdef| error 7") !=
            std::string::npos);

    // 退出作用域后恢复无前缀
    sink->captured.clear();
    gb::log::Info(std::source_location::current(), "plain");
    REQUIRE(sink->captured.find("plain") != std::string::npos);
    REQUIRE(sink->captured.find("tid=") == std::string::npos);

    spdlog::drop(gb::log::kLoggerName);
    if (previous)
        spdlog::register_logger(previous);
}


namespace
{

/// 真实回环 HTTP 测试服务（每个 SECTION 独立起停）。
class TraceEchoServer
{
public:
    using Server   = gb::http::Server<gb::http::HTTP>;
    using Response = Server::Response;
    using Request  = Server::Request;

    TraceEchoServer()
    {
        server_ = std::make_unique<Server>();
        server_->config.address = "127.0.0.1";
        server_->config.port    = 0;
        server_->resource["^/echo$"]["GET"] = [this](std::shared_ptr<Response> res,
                                                     std::shared_ptr<Request> req) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                handler_seen      = gb::trace::Current();
                handler_req_trace = req->trace_id();
            }
            res->write(gb::http::StatusCode::success_ok, "ok", {{"Content-Type", "text/plain"}});
            res->send();
        };
        server_->external_io_context = &io_;
        port = server_->bind();
        server_->accept_and_run();
        thread_ = std::thread([this]() { io_.run(); });
    }

    ~TraceEchoServer()
    {
        Stop();
    }

    void Stop()
    {
        if (thread_.joinable())
        {
            std::promise<void> done;
            auto future = done.get_future();
            Asio::post(io_, [this, &done]() {
                server_->stop();
                done.set_value();
            });
            future.wait();
            io_.stop();
            thread_.join();
        }
        server_.reset();
    }

    std::mutex                     mutex_;
    std::string                    handler_seen;
    std::string                    handler_req_trace;

public:
    uint16_t Port() const { return port; }

private:
    std::unique_ptr<Server> server_;
    Asio::io_context        io_;
    std::thread             thread_;
    uint16_t                port = 0;
};

} // namespace

TEST_CASE("trace: HTTP 请求头解析、上下文与响应头回写", "[unit][trace]")
{
    SECTION("合法请求头：归一化为小写、handler 可见、响应头回写")
    {
        TraceEchoServer echo;
        const std::string incoming = "ABCDEF0123456789ABCDEF0123456789";
        const std::string expected = ToLower(incoming);
        auto resp = RawGet(echo.Port(), "/echo", incoming);
        REQUIRE(resp.status == 200);
        REQUIRE(resp.body == "ok");
        REQUIRE(HeaderValue(resp.head, "X-Trace-Id") == expected);
        {
            std::lock_guard<std::mutex> lock(echo.mutex_);
            REQUIRE(echo.handler_seen == expected);
            REQUIRE(echo.handler_req_trace == expected);
        }
    }

    SECTION("缺少请求头：自动生成并回写")
    {
        TraceEchoServer echo;
        auto resp = RawGet(echo.Port(), "/echo");
        REQUIRE(resp.status == 200);
        const std::string echoed = HeaderValue(resp.head, "X-Trace-Id");
        REQUIRE(gb::trace::IsValid(echoed));
        REQUIRE(echoed.size() == gb::trace::kTraceIdLength);
        {
            std::lock_guard<std::mutex> lock(echo.mutex_);
            REQUIRE(echo.handler_seen == echoed);
            REQUIRE(echo.handler_req_trace == echoed);
        }
    }

    SECTION("非法请求头：忽略并重新生成")
    {
        TraceEchoServer echo;
        auto resp = RawGet(echo.Port(), "/echo", "bad value!!");
        REQUIRE(resp.status == 200);
        const std::string echoed = HeaderValue(resp.head, "X-Trace-Id");
        REQUIRE(gb::trace::IsValid(echoed));
        REQUIRE(echoed != "bad value!!");
    }

    SECTION("HTTP Client 自动附带当前 trace 上下文")
    {
        TraceEchoServer echo;
        const std::string id = "deadbeefdeadbeefdeadbeefdeadbeef";
        gb::http::Client<gb::http::HTTP> client("127.0.0.1:" + std::to_string(echo.Port()));
        client.config.timeout         = 5;
        client.config.timeout_connect = 5;

        {
            gb::trace::ScopedTrace guard(id);
            auto resp = client.request("GET", "/echo");
            REQUIRE(resp != nullptr);
            REQUIRE(resp->status_code == "200 OK");
            REQUIRE(resp->content.string() == "ok");
            REQUIRE(resp->header.find("X-Trace-Id") != resp->header.end());
            REQUIRE(resp->header.find("X-Trace-Id")->second == id);
        }
        {
            std::lock_guard<std::mutex> lock(echo.mutex_);
            REQUIRE(echo.handler_seen == id);
            REQUIRE(echo.handler_req_trace == id);
        }
    }
}

TEST_CASE("trace: ScopedTraceOptional 仅在有 id 时切换上下文", "[unit][trace]")
{
    const std::string id       = "0123456789abcdef0123456789abcdef";
    const std::string outer_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    gb::trace::Clear();

    SECTION("空 id 不改变当前上下文")
    {
        gb::trace::ScopedTrace outer(id);
        {
            gb::trace::ScopedTraceOptional guard("");
            REQUIRE(gb::trace::Current() == id);
        }
        REQUIRE(gb::trace::Current() == id);
    }

    SECTION("非空 id 设置并在析构时恢复")
    {
        gb::trace::ScopedTrace outer(outer_id);
        {
            gb::trace::ScopedTraceOptional guard(id);
            REQUIRE(gb::trace::Current() == id);
        }
        REQUIRE(gb::trace::Current() == outer_id);
    }

    SECTION("无上下文时空 id 保持为空")
    {
        gb::trace::ScopedTraceOptional guard("");
        REQUIRE_FALSE(gb::trace::HasCurrent());
    }
    gb::trace::Clear();
}
