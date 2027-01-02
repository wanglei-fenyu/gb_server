module;

#include <source_location>
#include <string>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <utility>
module gb.server.game.app;
import gb.base.log;
import gb.base.metrics;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.redis;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.game.core;
int GameWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_)
    {
        gb::log::Error(std::source_location::current(), "GameWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    // 注册处理器必须在 NetworkManager::Freeze() 之前（App::Run 保证该顺序）。
    if (shard_->nats_handlers)
        shard_->nats_handlers->Register();
    if (shard_->tcp_handlers)
        shard_->tcp_handlers->Register();
    // etcd 发现只由 shard 0 的 Worker 驱动：watch / ls 回调都回投到本线程，
    // 其他分片登录时通过加锁后的 ServiceDirectory 快照读当前可用 gate。
    if (deps_.shard_index == 0 && deps_.discovery && *deps_.discovery)
    {
        std::string err;
        if (!(*deps_.discovery)->Start(err))
            gb::log::Warn(std::source_location::current(), "GameWorkerLogic: gateway discovery not started: {}", err);
    }
    // 在线 scene 实例目录走 etcd watch，只由 shard 0 驱动，其余分片读加锁后的快照；
    // 片归属不再缓存，进场景时经 db 现查 Redis（deps_.resolver）。
    if (deps_.shard_index == 0)
    {
        std::string err;
        if (deps_.scenes && *deps_.scenes && !(*deps_.scenes)->Start(err))
            gb::log::Warn(std::source_location::current(), "GameWorkerLogic: scene discovery not started: {}", err);
        // 在线 db 实例目录：route.set 据此把请求定向给玩家所属 db owner。
        err.clear();
        if (deps_.db_directory && *deps_.db_directory && !(*deps_.db_directory)->Start(err))
            gb::log::Warn(std::source_location::current(), "GameWorkerLogic: db discovery not started: {}", err);
    }
    gb::log::Info(std::source_location::current(), "GameWorkerLogic: shard {}/{} started", deps_.shard_index,
             deps_.shards ? deps_.shards->Size() : 1);
    return 0;
}

int GameWorkerLogic::OnUpdate(float /*elapsed*/) { return 0; }

int GameWorkerLogic::OnTick(float elapsed)
{
    // 进程级负载只上报一次：由 shard 0 的 Worker 汇总全部分片玩家数。
    if (deps_.shard_index != 0 || !deps_.load || !*deps_.load)
        return 0;
    since_report_ += elapsed;
    if (since_report_ < static_cast<float>(deps_.report_interval_sec))
        return 0;
    since_report_ = 0.0f;
    std::string err;
    if (!(*deps_.load)->Report(err))
        gb::log::Warn(std::source_location::current(), "GameWorkerLogic: etcd load report failed: {}", err);
    return 0;
}

int GameWorkerLogic::OnCleanup()
{
    gb::log::Info(std::source_location::current(), "GameWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
