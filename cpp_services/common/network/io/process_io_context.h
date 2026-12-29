#include "gb_base_prelude.h"
import gb.base.define;

#pragma once
#include "network/asio_def.h"
#include <memory>

namespace gb
{

class IoServicePool;

/// 进程级共享 IO 池注册表。
///
/// 服务器进程（ServerApp）在 Server::Start() 之后把整个 IO 池注册进来，
/// 中间件（Redis/PG）通过 TryGet() 轮询获取池中的 io_context
/// （每次调用返回下一个 worker 的上下文，操作分散到整个池，避免集中到单个线程）。
/// 非服务器进程（db_test 等）未注册时 TryGet() 返回 nullptr，
/// 中间件回退到自建 io_context + 后台线程。
///
/// 生命周期：池由 ServerImpl 持有，进程退出时随 server_ 析构（~ServerImpl → Stop()）。
/// 中间件在受控关闭阶段（CloseRedisPool/ClosePgConnection）使用它时池必然还活着，
/// 且此处以 shared_ptr 持有，进一步保证池对象不会提前销毁。
class ProcessIoContext
{
public:
    static void Set(const std::shared_ptr<IoServicePool>& pool);

    /// 清除注册（关闭阶段调用，释放对 IO 池的额外持有）
    static void Clear();

    /// 轮询获取池中一个 io_context；未注册时返回 nullptr。
    static Asio::io_context* TryGet();

    /// 是否已注册共享 IO 池（纯检查，不推进轮询）。
    static bool HasPool();

private:
    static std::shared_ptr<IoServicePool>& Storage();
};

} // namespace gb
