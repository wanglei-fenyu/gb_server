#pragma once
#include <functional>

namespace gb_echobench
{
/// 全链路 echo 压测配置（client_test --bench 系列参数）
struct BenchConfig
{
    bool enabled = false; ///< 压测模式：N 连接恒定在飞，不跑现有业务
    int  seconds = 0;     ///< 压测时长（秒）
    int  conn    = 4;     ///< 并发 TCP(SSL) 连接数
    int  batch   = 200;   ///< 每连接恒定在飞消息数
};

/// 启动全链路 echo 压测：
///   N 条 SSL 连接 → client IO 线程收包 → Router → worker → 计数 + 补发
///   （server 侧原样 echo 回发）
/// 每秒采样打印瞬时 requests/s 与 msg/s（一条 echo 往返 = 上行 1 + 下行 1），
/// 结束后打印汇总并回调 on_done（在主线程帧循环执行，可在此调 App::Stop()）。
void StartEchoBench(const BenchConfig& config, std::function<void()> on_done);
} // namespace gb_echobench
