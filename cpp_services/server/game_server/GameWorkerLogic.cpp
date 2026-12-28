#include "GameWorkerLogic.h"

#include "log/log.h"

int GameWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_)
    {
        LOG_ERROR("GameWorkerLogic: shard {} not built", deps_.shard_index);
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
            LOG_WARN("GameWorkerLogic: gateway discovery not started: {}", err);
    }
    // 片寻址依赖的两个 etcd 目录同样只由 shard 0 驱动 watch，其余分片读快照。
    if (deps_.shard_index == 0)
    {
        std::string err;
        if (deps_.scenes && *deps_.scenes && !(*deps_.scenes)->Start(err))
            LOG_WARN("GameWorkerLogic: scene discovery not started: {}", err);
        err.clear();
        if (deps_.slices && *deps_.slices && !(*deps_.slices)->Start(err))
            LOG_WARN("GameWorkerLogic: slice catalog not started: {}", err);
    }
    LOG_INFO("GameWorkerLogic: shard {}/{} started", deps_.shard_index,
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
        LOG_WARN("GameWorkerLogic: etcd load report failed: {}", err);
    return 0;
}

int GameWorkerLogic::OnCleanup()
{
    LOG_INFO("GameWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
