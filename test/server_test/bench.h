#pragma once
#include "worker/worker_logic_interface.h"
#include <functional>
#include <memory>

namespace gb
{
class Worker;
}

namespace gb_bench
{
/// ping-pong 压测的空业务逻辑：消息链由闭包驱动，worker 只需队列与帧循环
class PingPongLogic : public gb::IWorkerLogic
{
public:
    virtual int OnStartup() override { return 0; }
    virtual int OnUpdate(float /*elapsed*/) override { return 0; }
    virtual int OnTick(float /*elapsed*/) override { return 0; }
    virtual int OnCleanup() override { return 0; }
};

/// 启动 W0 ↔ W1 批量链式 ping-pong 压测（纯内存消息往返，无网络层）
///
/// 链路：初始投递 batch_size 条 ping 到 W1 → W1 每条回 pong 到 W0 →
///       W0 收到 pong 计数并回发 ping（自维持，恒有 batch_size 条在飞）
/// batch_size 摊销跨线程唤醒开销（真实网络场景：消息批量进入 Worker）：
///   - batch=1   最坏情况，每条消息一次跨线程唤醒 + 帧循环
///   - batch=N   批量投递，唤醒开销被 N 条摊销，接近纯队列吞吐
/// 每秒采样打印瞬时 msg/s（一条往返 = ping + pong 两条消息），
/// 结束后打印汇总并回调 on_done（在主线程帧循环执行，可在此调 App::Stop()）。
void StartPingPong(const std::shared_ptr<gb::Worker>& w0,
                   const std::shared_ptr<gb::Worker>& w1,
                   int duration_sec,
                   int batch_size,
                   std::function<void()> on_done);
} // namespace gb_bench
