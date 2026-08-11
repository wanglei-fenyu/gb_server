#include "echobench.h"
#include "app/types.h"
#include "log/log.h"
#include "misc/res_path.h"
#include "network/io/client.h"
#include "network/manager/network_manager.h"
#include "network/router/message_type.h"
#include "protobuf/msg.pb.h"
#include "worker/worker_manager.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

namespace gb_echobench
{
namespace
{
std::atomic<uint64_t> g_echo_count{0};
std::atomic<int>      g_connected{0};
int                   g_total_conn = 0;
int                   g_batch      = 1;

/// client worker 线程执行：收到 server 的 echo，计数并补发一条（保持恒定在飞）
void OnEcho(const gb::SessionPtr& session, TestMsg msg)
{
    g_echo_count.fetch_add(1, std::memory_order_relaxed);

    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.type           = gb::MT_EchoBench;
    meta.user_unique_id = msg.index();
    session->Send(&meta, &msg);
}

/// 连接建立后发送初始 batch 条消息（IO 线程调用，Send 线程安全）
void SendInitialBatch(gb::Client* client)
{
    TestMsg msg;
    msg.set_index(1);
    msg.set_msg("bench");
    gb::Meta meta;
    meta.mode           = gb::MsgMode::Msg;
    meta.type           = gb::MT_EchoBench;
    meta.user_unique_id = 1;
    for (int i = 0; i < g_batch; ++i)
        client->Send(gb::ConnectId::Make(static_cast<uint32_t>(gb::CONNECT_TYPE::CT_GATEWAY), 0), &meta, &msg);
}
} // namespace

void StartEchoBench(const BenchConfig& config, std::function<void()> on_done)
{
    if (config.seconds <= 0 || config.conn <= 0)
        return;

    g_echo_count.store(0);
    g_connected.store(0);
    g_total_conn = config.conn;
    g_batch      = config.batch > 0 ? config.batch : 1;

    // 注册 echo 处理器（ListenMap 有互斥锁保护，任意线程可注册）
    gb::NetworkManager::Instance()->Listen(gb::MT_EchoBench, OnEcho, "TestMsg");

    // 每条连接 = 一个 Client 对象（ClientImpl 按 endpoint 复用 session）
    gb::ClientOptions options;
    options.transport_type  = gb::TRANSPORT_TYPE::KCP;
    options.keep_alive_time = -1;
    options.work_thread_num = 2; // 每连接 2 个 IO 线程，控制线程总量

    std::vector<std::shared_ptr<gb::Client>> clients;
    clients.reserve(config.conn);
    for (int i = 0; i < config.conn; ++i)
    {
        auto client = std::make_shared<gb::Client>(options);
        gb::NetworkManager::Instance()->Init(client.get());
        client->SetConnnectCallBack([client](const gb::SessionPtr&) {
            g_connected.fetch_add(1, std::memory_order_relaxed);
            SendInitialBatch(client.get());
        });
        clients.push_back(client);
    }

    auto [ip, port] = AppTypeMgr::Instance()->GetServerIpPort();
    std::string uir = ip + ":" + port;
    for (auto& client : clients)
        client->Connect(gb::CONNECT_TYPE::CT_GATEWAY, uir);

    // 统计线程：等所有连接建立后每秒采样，结束后回调 on_done（主线程）
    std::thread([config, on_done = std::move(on_done), clients = std::move(clients)]() mutable {
        // 等待连接建立（最长 10s）
        for (int i = 0; i < 100 && g_connected.load() < g_total_conn; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

        uint64_t last = g_echo_count.load();
        double   peak = 0.0;
        for (int elapsed = 1; elapsed <= config.seconds; ++elapsed)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const uint64_t now   = g_echo_count.load();
            const uint64_t delta = now - last;
            last                 = now;
            const double   req_s = static_cast<double>(delta);
            if (req_s > peak)
                peak = req_s;
            LOG_INFO("[ECHOBENCH] conn={} batch={} t={:>3}s  requests/s={:>10}  msg/s={:>12.0f}  total={}",
                     g_total_conn, g_batch, elapsed, delta, req_s * 2.0, now);
        }

        const uint64_t total     = g_echo_count.load();
        const double   avg_req_s = static_cast<double>(total) / config.seconds;
        LOG_INFO("[ECHOBENCH] DONE  conn={} batch={}  total_requests={}  avg_requests/s={:.0f}  peak_requests/s={:.0f}",
                 g_total_conn, g_batch, total, avg_req_s, peak);

        if (on_done)
            gb::WorkerManager::Instance()->PostToMain(std::move(on_done));
    }).detach();
}
} // namespace gb_echobench
