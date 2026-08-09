#include <catch2/catch_all.hpp>

// Catch2 定义了 CHECK 宏，与项目 log.h 中的 CHECK 冲突。
// 取消 Catch2 的 CHECK 定义，使用项目自身的版本。
// 测试代码中请使用 REQUIRE 替代。
#ifdef CHECK
#undef CHECK
#endif

#include "worker/worker_manager.h"
#include "log/log.h"

using namespace gb;

// =====================================================================
// 背压（Backpressure）测试
//
// 验证 Worker 队列水位逻辑：
//   1. 入队达到高水位 → IsOverloaded() == true
//   2. 排干到低水位以下 → IsOverloaded() == false（滞回恢复）
//   3. 硬上限（kHardQueueLimit）封顶队列积压（L4 兜底）
//
// 驱动模型：unit_tests 工程只 InitMainWorker（主线程即 main_worker，
// 无独立消费线程），middleware 测试靠手动 ProcessFrame 驱动。此处启动
// 一个辅助线程模拟 worker 帧循环（ProcessFrame + 1ms 间隔），通过
// "阻塞任务"冻结消费者来稳定触发过载：阻塞任务卡住帧循环 → 队列开始
// 堆积 → 高水位置位；释放后帧循环一次性排干全部积压 → 低水位复位。
//
// WorkerDriver 的 RAII 顺序（先声明 driver、后声明 GateGuard）保证任何
// REQUIRE 失败提前退出时：GateGuard 先析构释放门闩 → 消费者线程解除
// 阻塞 → driver 析构 stop + join 成功，不污染后续测试。
// =====================================================================

namespace
{
// 模拟 worker 帧循环的消费者线程；析构时停止并 join
struct WorkerDriver
{
    std::shared_ptr<gb::Worker> worker;
    std::atomic<bool>           stop{false};
    std::thread                  th;

    explicit WorkerDriver(const std::shared_ptr<gb::Worker>& w) : worker(w)
    {
        th = std::thread([this]() {
            while (!stop.load())
            {
                worker->ProcessFrame(0.0f);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }

    ~WorkerDriver()
    {
        stop.store(true);
        if (th.joinable())
            th.join();
    }
};

// 门闩共享状态：unlocked 置位前阻塞任务卡在 cv.wait 上
struct GateState
{
    std::shared_ptr<std::atomic<bool>>          entered;
    std::shared_ptr<std::atomic<bool>>          unlocked;
    std::shared_ptr<std::mutex>                 mtx;
    std::shared_ptr<std::condition_variable>    cv;
};

GateState MakeGate()
{
    GateState g;
    g.entered  = std::make_shared<std::atomic<bool>>(false);
    g.unlocked = std::make_shared<std::atomic<bool>>(false);
    g.mtx      = std::make_shared<std::mutex>();
    g.cv       = std::make_shared<std::condition_variable>();
    return g;
}

// 投递阻塞任务（先于 GateGuard 声明的 driver 会卡在排干上）
void PostBlockingTask(WorkerPtr worker, const GateState& g)
{
    worker->Post([g]() {
        g.entered->store(true);
        std::unique_lock<std::mutex> lk(*g.mtx);
        g.cv->wait(lk, [g] { return g.unlocked->load(); });
    });
}

// 等待门闩状态成立（带超时）
bool WaitFor(std::function<bool()> cond, int timeout_ms = 3000)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!cond() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return cond();
}

// 释放门闩
void ReleaseGate(const GateState& g)
{
    g.unlocked->store(true);
    g.cv->notify_all();
}
} // namespace

// ── 过载与恢复（滞回）──────────────────────────────────────────────

TEST_CASE("worker: backpressure overload & recovery", "[worker]")
{
    // 本工程只有 main_worker（index=0），无 Normal worker；机制一致
    auto worker = WorkerManager::Instance()->GetWorker(0);
    REQUIRE(worker != nullptr);

    // 收缩阈值便于测试（原默认 4096/2048）
    worker->SetBackpressureThresholds(200, 50);

    // 帧循环消费者线程
    WorkerDriver driver(worker);

    auto gate = MakeGate();
    struct GateGuard
    {
        const GateState& g;
        ~GateGuard() { ReleaseGate(const_cast<GateState&>(g)); }
    };
    GateGuard guard{gate}; // 后声明：REQUIRE 失败时先于 driver 析构，释放门闩

    // 1. 阻塞任务进入帧循环（消费者冻结，队列开始堆积）
    PostBlockingTask(worker, gate);
    REQUIRE(WaitFor([&gate] { return gate.entered->load(); }));

    // 2. 堆积任务直到触发高水位
    {
        int posted = 0;
        while (!worker->IsOverloaded() && posted < 10000)
        {
            worker->Post([]() { /* no-op 积压任务 */ });
            ++posted;
        }
        REQUIRE(worker->IsOverloaded());
    }

    // 3. 释放门闩：消费者排干积压，应恢复到低水位以下（滞回复位）
    ReleaseGate(gate);
    REQUIRE(WaitFor([worker] { return !worker->IsOverloaded(); }));

    // 恢复默认阈值，避免影响其他测试
    worker->SetBackpressureThresholds(4096, 2048);
}

// ── 硬上限封顶队列积压（L4 兜底）──────────────────────────────────

// 过载状态下 EnqueueTask 拒绝入队（Post 内部吞掉返回值无法直接观察），
// 此处验证队列积压量最终收敛：冻结消费后连续 Post，队列长度被
// kHardQueueLimit（16384）封顶，不再无限增长。
TEST_CASE("worker: backpressure hard limit caps queue growth", "[worker]")
{
    auto worker = WorkerManager::Instance()->GetWorker(0);
    REQUIRE(worker != nullptr);

    worker->SetBackpressureThresholds(200, 50);

    WorkerDriver driver(worker);

    auto gate = MakeGate();
    struct GateGuard
    {
        const GateState& g;
        ~GateGuard() { ReleaseGate(const_cast<GateState&>(g)); }
    };
    GateGuard guard{gate};

    PostBlockingTask(worker, gate);
    REQUIRE(WaitFor([&gate] { return gate.entered->load(); }));

    // 连续 Post 远超硬上限（16384）的任务量
    for (int i = 0; i < 50000; ++i)
        worker->Post([]() { /* no-op */ });

    // 硬上限已生效：积压不会超过 kHardQueueLimit（size_approx 为近似值，放宽边界）
    size_t queued = worker->GetPendingTaskCount();
    REQUIRE(queued < 20000);

    // 释放门闩，清空积压
    ReleaseGate(gate);
    REQUIRE(WaitFor([worker] { return worker->GetPendingTaskCount() == 0; }));

    worker->SetBackpressureThresholds(4096, 2048);
}
