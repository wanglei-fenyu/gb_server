#include "bench.h"
#include "log/log.h"
#include "worker/worker.h"
#include "worker/worker_manager.h"

#include <atomic>
#include <chrono>
#include <thread>

namespace gb_bench
{
namespace
{
std::atomic<uint64_t>              g_round_trips{0};
std::shared_ptr<gb::Worker>        g_w0;
std::shared_ptr<gb::Worker>        g_w1;
int                                g_batch = 1;

void OnReceivePing();
void OnReceivePong();

/// W1 线程执行：收到 ping，回 pong 给 W0
void OnReceivePing()
{
    g_w0->Post(OnReceivePong);
}

/// W0 线程执行：收到 pong，计数并回发 ping 给 W1（自维持链路）
void OnReceivePong()
{
    g_round_trips.fetch_add(1, std::memory_order_relaxed);
    g_w1->Post(OnReceivePing);
}

/// 公共统计：每秒采样打印瞬时 msg/s，结束后汇总并回调 on_done（主线程帧循环执行）
void RunStats(int duration_sec, std::function<void()> on_done)
{
    std::thread([duration_sec, on_done = std::move(on_done)]() {
        uint64_t last = g_round_trips.load();
        double   peak = 0.0;

        for (int elapsed = 1; elapsed <= duration_sec; ++elapsed)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            // 自愈：首秒无往返则重发整批（worker 线程启动竞态兜底）
            if (elapsed == 1 && g_round_trips.load() == 0)
            {
                auto w1 = g_w1;
                gb::WorkerManager::Instance()->PostToMain([w1]() {
                    for (int i = 0; i < g_batch; ++i)
                        w1->Post(OnReceivePing);
                });
            }

            const uint64_t now_count   = g_round_trips.load();
            const uint64_t round_delta = now_count - last;
            last                       = now_count;
            const double   msg_per_sec = static_cast<double>(round_delta) * 2.0; // ping + pong
            if (msg_per_sec > peak)
                peak = msg_per_sec;

            LOG_INFO("[BENCH] batch={:<5} t={:>3}s  round_trips/s={:>10}  msg/s={:>12.0f}  total={}",
                     g_batch, elapsed, round_delta, msg_per_sec, now_count);
        }

        const uint64_t total       = g_round_trips.load();
        const double   avg_rt_sec  = static_cast<double>(total) / duration_sec;
        const double   avg_msg_sec = static_cast<double>(total) * 2.0 / duration_sec;
        LOG_INFO("[BENCH] DONE  batch={}  total_round_trips={}  avg_round_trips/s={:.0f}  avg_msg/s={:.0f}  peak_msg/s={:.0f}",
                 g_batch, total, avg_rt_sec, avg_msg_sec, peak);

        if (on_done)
            gb::WorkerManager::Instance()->PostToMain(std::move(on_done));
    }).detach();
}
} // namespace

void StartPingPong(const std::shared_ptr<gb::Worker>& w0,
                   const std::shared_ptr<gb::Worker>& w1,
                   int duration_sec,
                   int batch_size,
                   std::function<void()> on_done)
{
    if (!w0 || !w1 || duration_sec <= 0)
        return;

    // 帧率提到 1ms：enqueue 后 notify 可能丢失（目标 worker 未在等待），
    // 高帧率把"睡满一帧"的最坏延迟从 33ms 压到 1ms
    w0->SetFrameRate(1000);
    w1->SetFrameRate(1000);

    g_w0 = w0;
    g_w1 = w1;
    g_batch = batch_size > 0 ? batch_size : 1;
    g_round_trips.store(0);

    // 经主线程帧循环发起初始 batch 条 ping，保证投递可靠（main_worker 在 Init 阶段已运行）
    gb::WorkerManager::Instance()->PostToMain([w1]() {
        for (int i = 0; i < g_batch; ++i)
            w1->Post(OnReceivePing);
    });

    RunStats(duration_sec, std::move(on_done));
}
} // namespace gb_bench
