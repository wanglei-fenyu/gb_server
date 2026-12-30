module;

#include <source_location>
#include <string>
#include <asio.hpp>
#include <asio/error.hpp>
#include <cstdint>
#include <memory>
#include <vector>
module gb.server.db.app;
import gb.base.log;
import gb.base.metrics;
import gb.base.security;
import gb.contracts;
import gb.middleware.etcd;
import gb.middleware.nats;
import gb.middleware.redis;
import gb.net.http;
import gb.net.io;
import gb.runtime.app;
import gb.runtime.worker;
import gb.server.db.core;
int DbWorkerLogic::OnStartup()
{
    if (deps_.shards)
        shard_ = deps_.shards->At(deps_.shard_index);
    if (!shard_ || !shard_->nats_handlers)
    {
        gb::log::Error(std::source_location::current(), "DbWorkerLogic: shard {} not built", deps_.shard_index);
        return -1;
    }
    // OnStartup 在所属 Worker 线程执行：登记的处理器/分片槽位归属该 Worker。
    shard_->nats_handlers->Register();
    // 服务发现只由 shard 0 的 Worker 驱动：watch / ls 回调都回投到本线程，
    // 其他分片（以及 HTTP 线程）通过加锁后的 ServiceDirectory 快照读在线实例。
    if (deps_.shard_index == 0 && deps_.discovery && *deps_.discovery)
    {
        std::string err;
        if (!(*deps_.discovery)->Start(err))
            gb::log::Warn(std::source_location::current(), "DbWorkerLogic: service discovery not started: {}", err);
    }
    gb::log::Info(std::source_location::current(), "DbWorkerLogic: shard {}/{} started", deps_.shard_index,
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
    gb::log::Info(std::source_location::current(), "DbWorkerLogic: cleanup shard={}", deps_.shard_index);
    return 0;
}
