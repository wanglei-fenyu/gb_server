// ============================================================================
// gb.test.common — 测试公共辅助模块（S9 由 tests/common/*.h 合并为模块）
//
// 合并原 test_common.h / bench_util.h / config_fixture.h / echo_client.h /
// loopback_server.h 中的 testutil 辅助；Catch2 断言宏不能跨模块导出，
// 测试翻译单元需自行包含 Catch2 头（第三方头）。
// ============================================================================
module;
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

export module gb.test.common;
export import gb.base.buffer;
export import gb.base.config;
export import gb.base.define;
export import gb.net.base;
export import gb.net.io;
export import gb.net.stream;

export {
namespace testutil
{
// ── 源自 test_common.h ──────────────────────────────────────────────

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

/// 项目根目录（以 __FILE__ 为基准：tests/common/test_common.cppm → 上三级）。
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

// ── 源自 bench_util.h ──────────────────────────────────────────────

struct BenchStats
{
    double ns_per_op{0.0};
    double ops_per_sec{0.0};
    double mb_per_sec{0.0};
};

inline volatile uint64_t g_bench_sink = 0;

/// 运行基准：先 warmup 次预热，再执行 iters 次并统计。
/// bytes_per_op > 0 时额外打印吞吐 MB/s。
template <typename Fn>
BenchStats Measure(const char* name, int64_t bytes_per_op, int warmup, int iters, Fn&& fn)
{
    for (int i = 0; i < warmup; ++i)
        fn();

    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; ++i)
        fn();
    const auto t1 = std::chrono::steady_clock::now();

    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

    BenchStats s;
    s.ns_per_op   = ns / iters;
    s.ops_per_sec = static_cast<double>(iters) / (ns / 1e9);
    s.mb_per_sec  = bytes_per_op > 0
                        ? (static_cast<double>(bytes_per_op) * iters) / (ns / 1e9) / (1024.0 * 1024.0)
                        : 0.0;

    if (bytes_per_op > 0)
    {
        std::printf("  %-44s %10.1f ns/op %14.0f ops/s %9.1f MB/s\n",
                    name, s.ns_per_op, s.ops_per_sec, s.mb_per_sec);
    }
    else
    {
        std::printf("  %-44s %10.1f ns/op %14.0f ops/s\n",
                    name, s.ns_per_op, s.ops_per_sec);
    }
    std::fflush(stdout);
    return s;
}

inline void PrintBenchTitle(const char* title)
{
    std::printf("\n=== %s ===\n", title);
    std::fflush(stdout);
}

// ── 源自 config_fixture.h ──────────────────────────────────────────────

class ConfigFixture
{
public:
    ConfigFixture(const std::string& yml, const std::string& env)
    {
        dir_ = std::filesystem::temp_directory_path() /
               ("gb_cfg_fix_" +
                std::to_string(static_cast<long long>(
                    std::chrono::steady_clock::now().time_since_epoch().count())));
        std::filesystem::create_directories(dir_);
        yml_path_ = (dir_ / "config.yml").string();
        env_path_ = (dir_ / ".env").string();
        WriteYml(yml);
        WriteEnv(env);
        loader_ = gb::config::ConfigLoader::Instance();
        loader_->SetPaths(yml_path_, env_path_);
        loader_->SetInstanceId(1);
    }

    ~ConfigFixture()
    {
        // 复原到项目自带配置，避免单例残留影响其它套件
        const auto root = ProjectRoot() / "resource" / "config";
        loader_->SetPaths((root / "config.yml").string(), (root / ".env").string());
        loader_->SetInstanceId(1);
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void WriteYml(const std::string& content) const { Write(yml_path_, content); }
    void WriteEnv(const std::string& content) const { Write(env_path_, content); }

    bool Load(std::string& err)
    {
        loader_->SetPaths(yml_path_, env_path_);
        return loader_->Load(err);
    }

    gb::config::ConfigLoader* Loader() const { return loader_; }

private:
    static void Write(const std::string& path, const std::string& content)
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    std::filesystem::path       dir_;
    std::string                 yml_path_;
    std::string                 env_path_;
    gb::config::ConfigLoader*   loader_ = nullptr;
};

/// 最小可用配置：端口分块参数 + 服务类型表 + 实例表 + 常用段；测试可整体替换或字符串追加。
inline std::string MinimalConfigYml()
{
    return R"yml(cluster: "${GB_CLUSTER}"
bind_ip: "${GB_BIND_IP}"
port_stride: 100
port_bases:
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }
instances:
  db:      [1]
  game:    [1]
  scene:   [1]
  gateway: [1]
  login:   [1]
  mail:    [1]
  chat:    [1]
admin:
  token: "${GB_ADMIN_TOKEN}"
pgsql:
  host: "${GB_PG_HOST}"
  port: "5432"
  user: "fys"
  password: "${GB_PG_PASSWORD}"
  database: "mydb"
redis:
  host: "${GB_REDIS_HOST}"
  port: "6379"
  password: "${GB_REDIS_PASSWORD}"
session:
  ttl_sec: 86400
log:
  level: info
  dir: logs
  console: true
  async: true
  max_size_mb: 100
  max_files: 10
lua:
  watch: false
  debug: false
  dir: ../script
)yml";
}

inline std::string MinimalEnv()
{
    return R"env(GB_CLUSTER=win_dev
GB_BIND_IP=127.0.0.1
GB_ADMIN_TOKEN=0123456789abcdef
GB_PG_HOST=192.168.31.186
GB_PG_PASSWORD=pg-test-secret
GB_REDIS_HOST=127.0.0.1
GB_REDIS_PASSWORD=redis-test-secret
)env";
}

// ── 源自 echo_client.h ──────────────────────────────────────────────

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

    ClientRuntime()
        : guard(std::make_shared<Asio::executor_work_guard<gb::IoService::executor_type>>(
              Asio::make_work_guard(io)))
        , thread([this]() { io.run(); })
    {
    }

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

// ── 源自 loopback_server.h ──────────────────────────────────────────────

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
}
