#include "DbWorkerLogic.h"

#include "log/log.h"

int DbWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_ || !shard_->nats_handlers)
    {
        LOG_ERROR("DbWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    // OnStartup 在所属 Worker 线程执行：登记的处理器/分片槽位归属该 Worker。
    shard_->nats_handlers->Register();
    LOG_INFO("DbWorkerLogic: shard {}/{} started", deps_.shard_index,
             deps_.shards ? deps_.shards->Size() : 1);
    return 0;
}

int DbWorkerLogic::OnUpdate(float /*elapsed*/)
{
    return 0;
}

int DbWorkerLogic::OnTick(float /*elapsed*/)
{
    return 0;
}

int DbWorkerLogic::OnCleanup()
{
    LOG_INFO("DbWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
