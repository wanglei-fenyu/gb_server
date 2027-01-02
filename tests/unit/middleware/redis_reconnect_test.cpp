#include <climits>
#include <map>
#include <iostream>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <string_view>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <memory>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <string.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <spdlog/spdlog.h>
#include <source_location>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <type_traits>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <chrono>
#include <utility>
#include <cstdint>
#include <cstddef>

import gb.base.define;
import gb.base.metrics;
import gb.middleware.redis;
import gb.net.base;
import gb.runtime.redis;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/redis_reconnect_test.cpp — Redis 连接级自动重连测试
//
// 使用进程内假 Redis 服务端（最小 RESP 协议：PING/HELLO/SELECT），不依赖外部服务：
//   1. 首次连接完成握手（PING → +PONG，HELLO → -ERR 回退 RESP2）。
//   2. 服务端主动断开连接。
//   3. 验证连接在 200ms 退避后自动重连到假服务端第二次 accept。
//   4. 重连后 AsyncPing 能正常收到 +PONG 回调。
// ============================================================================



using namespace testutil;

namespace
{

class FakeRedisServer
{
public:
    FakeRedisServer()
        : acceptor_(io_)
    {
        Asio::ip::tcp::endpoint ep(Asio::ip::tcp::v4(), 0);
        acceptor_.open(ep.protocol());
        acceptor_.set_option(Asio::socket_base::reuse_address(true));
        acceptor_.bind(ep);
        acceptor_.listen();
        port_ = acceptor_.local_endpoint().port();
        thread_ = std::thread([this]() { Run(); });
    }

    ~FakeRedisServer()
    {
        Close();
    }

    uint16_t Port() const { return port_; }
    int      Accepted() const { return accepted_.load(); }

    /// 放行：关闭第一条连接，触发客户端断线检测与自动重连
    void AllowFirstClose()
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            allow_first_close_ = true;
        }
        cv_.notify_all();
    }

    /// 等待服务端线程结束（测试在客户端断开后调用）
    void Join()
    {
        if (thread_.joinable())
            thread_.join();
    }

    /// 停止：置关闭标志、唤醒等待并回收服务端线程
    void Close()
    {
        if (!closed_.exchange(true))
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                allow_first_close_ = true;
            }
            cv_.notify_all();
        }
        Join();
    }

private:
    static bool ReadLine(Asio::ip::tcp::socket& s, std::string& line)
    {
        line.clear();
        for (;;)
        {
            char               c  = 0;
            Asio::error_code   ec;
            const size_t       n  = Asio::read(s, Asio::buffer(&c, 1), ec);
            if (ec || n == 0)
                return false;
            if (c == '\n')
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                return true;
            }
            line.push_back(c);
            if (line.size() > 4096)
                return false;
        }
    }

    static bool ReadCommand(Asio::ip::tcp::socket& s, std::vector<std::string>& args)
    {
        args.clear();
        std::string line;
        if (!ReadLine(s, line))
            return false;
        if (line.empty() || line[0] != '*')
            return false;
        const int n = std::atoi(line.c_str() + 1);
        if (n <= 0 || n > 64)
            return false;
        for (int i = 0; i < n; ++i)
        {
            if (!ReadLine(s, line))
                return false;
            if (line.empty() || line[0] != '$')
                return false;
            const int len = std::atoi(line.c_str() + 1);
            if (len < 0 || len > 1 << 20)
                return false;
            std::string arg(static_cast<size_t>(len), '\0');
            Asio::error_code ec;
            if (len > 0)
            {
                Asio::read(s, Asio::buffer(arg.data(), arg.size()), ec);
                if (ec)
                    return false;
            }
            char crlf[2];
            Asio::read(s, Asio::buffer(crlf, 2), ec);
            if (ec)
                return false;
            args.push_back(std::move(arg));
        }
        return true;
    }

    static std::string Upper(std::string s)
    {
        for (char& c : s)
        {
            if (c >= 'a' && c <= 'z')
                c = static_cast<char>(c - 'a' + 'A');
        }
        return s;
    }

    static void ServeConnection(Asio::ip::tcp::socket& s, bool first)
    {
        std::vector<std::string> args;
        while (ReadCommand(s, args))
        {
            const std::string cmd = Upper(args[0]);
            std::string       reply;
            if (cmd == "PING")
                reply = "+PONG\r\n";
            else if (cmd == "HELLO")
                reply = "-ERR unknown command 'HELLO'\r\n";
            else if (cmd == "AUTH" || cmd == "SELECT")
                reply = "+OK\r\n";
            else
                reply = "+OK\r\n";

            Asio::error_code ec;
            Asio::write(s, Asio::buffer(reply), ec);
            if (ec)
                return;

            if (first && cmd == "HELLO")
                return; // 首连接握手完成后返回，由 Run 等待授权后再关闭
        }
    }

    void Run()
    {
        // 非阻塞 accept + 轮询，保证 Close() 时线程可及时退出（避免析构 join 卡死）
        acceptor_.non_blocking(true);
        for (int conn_no = 0; conn_no < 2 && !closed_.load(); )
        {
            Asio::ip::tcp::socket sock(io_);
            Asio::error_code       ec;
            acceptor_.accept(sock, ec);
            if (ec == Asio::error::would_block || ec == Asio::error::try_again)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (ec)
                break;
            sock.non_blocking(false, ec);
            ++accepted_;

            const bool first = (conn_no == 0);
            ServeConnection(sock, first);

            if (first)
            {
                // 等待测试放行后主动断开，模拟服务端踢连接
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this]() { return allow_first_close_ || closed_.load(); });
                if (closed_.load())
                    break;
            }

            Asio::error_code close_ec;
            sock.shutdown(Asio::ip::tcp::socket::shutdown_both, close_ec);
            sock.close(close_ec);
            ++conn_no;
        }
    }

private:
    Asio::io_context              io_;
    Asio::ip::tcp::acceptor       acceptor_;
    std::thread                   thread_;
    uint16_t                      port_{0};
    std::atomic<int>              accepted_{0};
    std::atomic<bool>             closed_{false};
    std::mutex                    mu_;
    std::condition_variable       cv_;
    bool                          allow_first_close_{false};
};

} // namespace

TEST_CASE("redis reconnect: 断线后自动重连并可继续收发", "[unit][redis]")
{
    auto& reg = gb::metrics::Registry::Instance();
    const double reconnect_attempts_before = reg.CounterValue("gb_redis_reconnect_attempts_total");
    const double reconnect_success_before  = reg.CounterValue("gb_redis_reconnect_success_total");
    const double connected_before          = reg.GaugeValue("gb_redis_connected");

    FakeRedisServer srv;

    Asio::io_context io;
    auto             guard = Asio::make_work_guard(io);
    std::thread      io_thread([&io]() { io.run(); });

    {
        RedisConnection conn(io);
        RedisConfig     cfg;
        cfg.host       = "127.0.0.1";
        cfg.port       = srv.Port();
        cfg.db_index   = 0;
        cfg.timeout_ms = 2000;

        conn.SetAutoReconnect(true);
        REQUIRE(conn.Connect(cfg));
        REQUIRE(conn.IsConnected());
        REQUIRE(reg.GaugeValue("gb_redis_connected") == Catch::Approx(connected_before + 1));

        // 等待首连接握手完成
        const auto wait_until = [](auto&& pred, int ms) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (pred())
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return pred();
        };

        REQUIRE(wait_until([&]() { return srv.Accepted() >= 1; }, 2000));

        // 服务端断开首连接 -> 客户端应自动重连（指数退避初始 200ms）
        srv.AllowFirstClose();

        REQUIRE(wait_until([&]() { return srv.Accepted() >= 2 && conn.IsConnected(); }, 5000));

        // 重连指标：至少发生一次重连尝试且成功
        REQUIRE(reg.CounterValue("gb_redis_reconnect_attempts_total") ==
                Catch::Approx(reconnect_attempts_before + 1));
        REQUIRE(reg.CounterValue("gb_redis_reconnect_success_total") ==
                Catch::Approx(reconnect_success_before + 1));
        REQUIRE(reg.GaugeValue("gb_redis_connected") == Catch::Approx(connected_before + 1));

        // 重连后命令收发正常
        std::atomic<bool>        done{false};
        std::atomic<bool>        got_ok{false};
        std::atomic<bool>        got_err{false};
        conn.AsyncPing([&](RedisError err, bool ok) {
            got_err.store(static_cast<bool>(err));
            got_ok.store(ok);
            done.store(true);
        });
        REQUIRE(wait_until([&]() { return done.load(); }, 3000));
        REQUIRE_FALSE(got_err.load());
        REQUIRE(got_ok.load());

        // 同步接口：在调用线程阻塞等待同一连接返回结果
        REQUIRE(conn.SyncPing().ok());
        REQUIRE(conn.SyncSet("sync_key", "sync_val").ok());
        auto [get_err, get_val] = conn.SyncGet("sync_key");
        REQUIRE(get_err.ok());
        REQUIRE(get_val == "OK"); // 假服务端对任意命令回 +OK
        auto [call_err, call_val] = conn.SyncCall("PING", {});
        REQUIRE(call_err.ok());
        REQUIRE(call_val.is_str());
        REQUIRE(call_val.as_str() == "PONG");

        // 主动断开后不应再重连
        conn.Disconnect();
        const int accepted_after = srv.Accepted();
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        REQUIRE(srv.Accepted() == accepted_after);
        REQUIRE_FALSE(conn.IsConnected());
        REQUIRE(reg.GaugeValue("gb_redis_connected") == Catch::Approx(connected_before));
    }

    srv.Close();
    guard.reset();
    io.stop();
    io_thread.join();
}

TEST_CASE("redis sync: 未连接与 IO 线程调用直接返回错误", "[unit][redis]")
{
    Asio::io_context io;
    RedisConnection  conn(io);

    // 未连接：直接返回错误，不阻塞
    auto [err, val] = conn.SyncGet("k");
    REQUIRE_FALSE(err.ok());
    CHECK(err.message.find("not connected") != std::string::npos);
    CHECK(val.empty());
    CHECK_FALSE(conn.SyncPing().ok());
    CHECK_FALSE(conn.SyncSet("k", "v").ok());

    // 在 Redis IO 线程上调用同步接口：立即报错，不会自阻塞死锁
    std::string io_err;
    Asio::post(io, [&]() {
        auto [e, v] = conn.SyncGet("k");
        io_err = e.message;
    });
    io.run();
    CHECK(io_err.find("io thread") != std::string::npos);
}

TEST_CASE("redis runtime: Close 后连接对象保留到 Release，停服期原始指针仍安全", "[unit][redis][redis_runtime]")
{
    FakeRedisServer srv;

    auto& runtime = gb::RedisRuntime::Instance();
    runtime.Release();

    Asio::io_context io;
    auto             guard = Asio::make_work_guard(io);
    std::thread      io_thread([&io]() { io.run(); });

    RedisConfig cfg;
    cfg.host       = "127.0.0.1";
    cfg.port       = srv.Port();
    cfg.pool_size  = 1;
    cfg.timeout_ms = 2000;
    std::string err;
    REQUIRE(runtime.Init(cfg, io, err));

    // 等待异步建连完成，取得原始连接/池指针（模拟 AuthService/RouteStore 等长期持有）。
    RedisConnection* conn = nullptr;
    const auto       deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline)
    {
        conn = runtime.GetConnection();
        if (conn)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(conn != nullptr);
    RedisConnectionPool* pool = runtime.Pool();
    REQUIRE(pool != nullptr);

    // 关闭时仍有在途命令：回调必须被完成（"connection closed" 或服务端回复），不能悬空。
    std::atomic<bool> cb_done{false};
    conn->AsyncGet("k", [&cb_done](RedisError, std::string) { cb_done.store(true); });

    runtime.Close();
    {
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!cb_done.load() && std::chrono::steady_clock::now() < wait_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(cb_done.load());

    // 停服阶段 1~3：Runtime 对外已不可用，但之前取得的 pool/conn 原始指针仍指向存活对象。
    CHECK_FALSE(runtime.IsInitialized());
    CHECK(runtime.Pool() == nullptr);
    CHECK(runtime.GetConnection() == nullptr);
    CHECK(pool->GetConnection() == nullptr);
    CHECK(pool->Size() == 0);
    CHECK_FALSE(pool->IsHealthy());
    CHECK_FALSE(conn->IsConnected());

    // 断连后延迟提交的命令在仍存活的连接对象上快速失败，而不是解引用已释放连接。
    std::atomic<bool> late_done{false};
    std::atomic<bool> late_err{false};
    conn->AsyncPing([&late_done, &late_err](RedisError e, bool) {
        late_err.store(static_cast<bool>(e));
        late_done.store(true);
    });
    {
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!late_done.load() && std::chrono::steady_clock::now() < wait_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(late_done.load());
    CHECK(late_err.load());

    // 停服阶段 4：先停止 IO 线程，再 Release（跳过连接析构的 IO 屏障，直接清理）。
    guard.reset();
    io.stop();
    io_thread.join();
    runtime.Release();
    runtime.Release(); // 幂等

    // Release 后可重新初始化（重建连接池）；放行假服务端首连接以接受第二个连接。
    srv.AllowFirstClose();
    Asio::io_context io2;
    auto             guard2 = Asio::make_work_guard(io2);
    std::thread      io_thread2([&io2]() { io2.run(); });
    REQUIRE(runtime.Init(cfg, io2, err));
    bool reconnected = false;
    const auto reinit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < reinit_deadline)
    {
        if (runtime.GetConnection() != nullptr)
        {
            reconnected = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(reconnected);
    runtime.Close();
    guard2.reset();
    io2.stop();
    io_thread2.join();
    runtime.Release();
    srv.Close();
}

TEST_CASE("redis sync: 实连读写（设置 GB_TEST_REDIS_HOST 时运行）", "[unit][redis]")
{
    const char* host = std::getenv("GB_TEST_REDIS_HOST");
    if (!host || !*host)
    {
        WARN("GB_TEST_REDIS_HOST 未设置，跳过同步接口实连测试");
        return;
    }

    RedisConfig cfg;
    cfg.host = host;
    if (const char* v = std::getenv("GB_TEST_REDIS_PORT"); v && *v)
        cfg.port = static_cast<uint16_t>(std::stoi(v));
    if (const char* v = std::getenv("GB_TEST_REDIS_PASSWORD"))
        cfg.password = v;
    if (const char* v = std::getenv("GB_TEST_REDIS_DB"); v && *v)
        cfg.db_index = std::stoi(v);
    cfg.timeout_ms = 3000;

    Asio::io_context io;
    auto             guard = Asio::make_work_guard(io);
    std::thread      io_thread([&io]() { io.run(); });

    {
        RedisConnection conn(io);
        REQUIRE(conn.Connect(cfg));
        REQUIRE(conn.SyncPing().ok());

        const auto        now = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string prefix = "gb:sync:test:" + std::to_string(now) + ":";

        // KV
        const std::string k = prefix + "kv";
        REQUIRE(conn.SyncSet(k, "hello").ok());
        {
            auto [err, val] = conn.SyncGet(k);
            REQUIRE(err.ok());
            CHECK(val == "hello");
        }
        {
            auto [err, exists] = conn.SyncExists(k);
            REQUIRE(err.ok());
            CHECK(exists);
        }
        {
            auto [err, ok] = conn.SyncExpire(k, 60);
            REQUIRE(err.ok());
            CHECK(ok);
            auto [terr, ttl] = conn.SyncTTL(k);
            REQUIRE(terr.ok());
            CHECK(ttl > 0);
        }
        {
            const std::string ik = prefix + "incr";
            auto [err, n] = conn.SyncIncrBy(ik, 10);
            REQUIRE(err.ok());
            CHECK(n == 10);
            auto [err2, n2] = conn.SyncIncr(ik);
            REQUIRE(err2.ok());
            CHECK(n2 == 11);
            conn.SyncDel(ik);
        }

        // Hash
        {
            const std::string hk = prefix + "hash";
            auto [e1, n] = conn.SyncHSet(hk, "f1", "v1");
            REQUIRE(e1.ok());
            CHECK(n == 1);
            auto [e2, v] = conn.SyncHGet(hk, "f1");
            REQUIRE(e2.ok());
            CHECK(v == "v1");
            auto [e3, len] = conn.SyncHLen(hk);
            REQUIRE(e3.ok());
            CHECK(len == 1);
            auto [e4, keys] = conn.SyncHKeys(hk);
            REQUIRE(e4.ok());
            REQUIRE(keys.size() == 1);
            CHECK(keys[0] == "f1");
            auto [e5, deleted] = conn.SyncHDel(hk, "f1");
            REQUIRE(e5.ok());
            CHECK(deleted == 1);
            conn.SyncDel(hk);
        }

        // List
        {
            const std::string lk = prefix + "list";
            auto [e1, n1] = conn.SyncLPush(lk, "a");
            REQUIRE(e1.ok());
            CHECK(n1 == 1);
            auto [e2, n2] = conn.SyncRPush(lk, "b");
            REQUIRE(e2.ok());
            CHECK(n2 == 2);
            auto [e3, len] = conn.SyncLLen(lk);
            REQUIRE(e3.ok());
            CHECK(len == 2);
            auto [e4, left] = conn.SyncLPop(lk);
            REQUIRE(e4.ok());
            CHECK(left == "a");
            auto [e5, right] = conn.SyncRPop(lk);
            REQUIRE(e5.ok());
            CHECK(right == "b");
            conn.SyncDel(lk);
        }

        // ZSet
        {
            const std::string zk = prefix + "zset";
            auto [e1, n1] = conn.SyncZAdd(zk, 1.5, "m1");
            REQUIRE(e1.ok());
            auto [e2, n2] = conn.SyncZAdd(zk, 2.5, "m2");
            REQUIRE(e2.ok());
            auto [e3, score] = conn.SyncZScore(zk, "m1");
            REQUIRE(e3.ok());
            CHECK(score == 1.5);
            auto [e4, card] = conn.SyncZCard(zk);
            REQUIRE(e4.ok());
            CHECK(card == 2);
            auto [e5, rank] = conn.SyncZRank(zk, "m2");
            REQUIRE(e5.ok());
            CHECK(rank == 1);
            auto [e6, count] = conn.SyncZCount(zk, 1.0, 2.0);
            REQUIRE(e6.ok());
            CHECK(count == 2);
            auto [e7, members] = conn.SyncZRange(zk, 0, -1, false);
            REQUIRE(e7.ok());
            CHECK(members.size() == 2);
            auto [e8, pairs] = conn.SyncZRangeWithScores(zk, 0, -1);
            REQUIRE(e8.ok());
            CHECK(pairs.size() == 2);
            auto [e9, inc] = conn.SyncZIncrBy(zk, "m1", 1.0);
            REQUIRE(e9.ok());
            CHECK(inc == 2.5);
            auto [e10, removed] = conn.SyncZRem(zk, "m1");
            REQUIRE(e10.ok());
            CHECK(removed == 1);
            conn.SyncDel(zk);
        }

        // 泛型命令
        {
            auto [err, val] = conn.SyncCall("PING", {});
            REQUIRE(err.ok());
            CHECK(val.has_value());
            auto [eerr, eval] = conn.SyncEval("return 42", {}, {});
            REQUIRE(eerr.ok());
            CHECK(eval.as_int() == 42);
        }

        // 清理
        auto [derr, d] = conn.SyncDel(k);
        REQUIRE(derr.ok());
        CHECK(d >= 1);
        conn.Disconnect();
    }

    guard.reset();
    io.stop();
    io_thread.join();
}
