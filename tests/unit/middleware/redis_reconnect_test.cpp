// ============================================================================
// tests/unit/middleware/redis_reconnect_test.cpp — Redis 连接级自动重连测试
//
// 使用进程内假 Redis 服务端（最小 RESP 协议：PING/HELLO/SELECT），不依赖外部服务：
//   1. 首次连接完成握手（PING → +PONG，HELLO → -ERR 回退 RESP2）。
//   2. 服务端主动断开连接。
//   3. 验证连接在 200ms 退避后自动重连到假服务端第二次 accept。
//   4. 重连后 AsyncPing 能正常收到 +PONG 回调。
// ============================================================================
#include "common/test_common.h"

#include "define/define.h"
#include "middleware/redis/redis_connection.h"
#include "observability/metrics.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
