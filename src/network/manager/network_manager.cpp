#include "network_manager.h"
#include "network/io/server.h"
#include "observability/metrics.h"
#include "worker/worker.h"
#include "worker/worker_manager.h"

NAMESPACE_BEGIN(gb)

void NetworkManager::Init(HandleInterface* handleInterface)
{
	if (!handleInterface)
	{
        LOG_ERROR("handle interface is nullptr");
        return;
	}
    handleInterface->SetReceivedCallBack([this](const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size) {
		OnReceiveCall(session, buffer, meta_size, data_size);
	});
	
}

void NetworkManager::UnListen(uint32_t type, std::string signal, int level)
{
	// uint64_t key = (((uint64_t)type) << 32) + id;
    uint32_t key      = type;
    std::lock_guard<std::mutex> lock(listen_mutex_);
	auto p_FunsIt = listen_function_map_.find(key);
	if (listen_function_map_.end() == p_FunsIt)
	{
		LOG_ERROR("message don't listen type:{}", type);
		return;
	}
	{
		listen_function_map_.erase(p_FunsIt);
	}
	// 冻结后热重载：写时复制发布新快照（删除该监听项）
	if (auto* old = frozen_listen_map_.load(std::memory_order_acquire))
	{
		std::lock_guard<std::mutex> flock(frozen_mutex_);
		old = frozen_listen_map_.load(std::memory_order_acquire);
		auto* snap = new ListenMap(*old);
		snap->erase(key);
		frozen_listen_map_.store(snap, std::memory_order_release);
	}
}

void NetworkManager::Send(Session* session, uint32_t type, uint64_t id, google::protobuf::Message& msg)
{
	gb::Meta meta;
	meta.user_unique_id = id;
	meta.type = type;
	session->Send(&meta, &msg);
}

void NetworkManager::Send(std::shared_ptr<Session> session, uint32 type, uint64_t id, google::protobuf::Message& msg)
{
	gb::Meta meta;
	meta.user_unique_id = id;
	meta.type = type;
	session->Send(&meta, &msg);
}

void NetworkManager::Send(Session* session, const Meta& meta, google::protobuf::Message& msg)
{
	session->Send(&meta, &msg);
}

void NetworkManager::Send(std::shared_ptr<Session> session, const Meta& meta, google::protobuf::Message& msg)
{
	session->Send(&meta, &msg);
}

void NetworkManager::ListenOption(uint32_t type, net_listen_fun f, std::string protoName)
{
    uint64_t key              = type;
    std::lock_guard<std::mutex> lock(listen_mutex_);
    // 已冻结（运行期 Lua 热重载重新注册处理器）：写时复制发布新的只读快照
    if (auto* old = frozen_listen_map_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_listen_map_.load(std::memory_order_acquire);
        auto* snap = new ListenMap(*old);
        (*snap)[key] = f;
        frozen_listen_map_.store(snap, std::memory_order_release);
        return;
    }
	listen_function_map_[key] = f;
}

void NetworkManager::CallImpl(RpcCallPtr call, std::string method, uint64_t id, sol::variadic_args& args)
{
	if (!call)
		return;
	gb::Meta meta;
	uint64_t method_key = MD5::MD5Hash64(method.c_str());
	meta.method = method_key;
	meta.mode = MsgMode::Request;
	meta.user_unique_id = id;
	// sequence和call->SetId在CallImpl(Meta&, RpcCallPtr, ReadBufferPtr)内部处理
	if (args.size() > 0)
	{
		std::vector<uint8_t> data = gb::msgpack::pack(args);
		WriteBuffer          write_buffer;
		write_buffer.Append((const char *)data.data(), data.size());
		ReadBufferPtr read_buffer(new ReadBuffer());
		write_buffer.SwapOut(read_buffer.get());
		CallImpl(meta, call, read_buffer);
	}
	else
	{
		CallImpl(meta, call);
	}
}

void NetworkManager::CallImpl(gb::Meta& meta, RpcCallPtr call, const ReadBufferPtr buffer)
{
	if (!call)
		return;

	// 将(worker_index << 32 | local_seq)编码到64位sequence字段
	// IO线程稍后解码此信息，将响应路由到正确的Worker
	// 无需访问任何共享映射
	auto worker = WorkerManager::Instance()->GetCurWorker();
	if (!worker)
	{
		LOG_ERROR("RPC call must be made from a worker thread");
		return;
	}

	uint32_t local_seq    = worker->AllocRpcSeq();
	uint32_t worker_index = worker->GetIndex();

	SequenceId sid;
	sid.index = worker_index;
	sid.seq   = local_seq;
	meta.sequence = sid.value;
	call->SetId(sid.value);
	call->SetWorkerInfo(worker_index, local_seq);

	// 存储到当前Worker的线程局部待处理映射中——无锁
	// 响应（或超时）将通过Worker::TakePendingRpc(local_seq)移除它
	// 在同一个Worker线程中
	worker->StorePendingRpc(local_seq, call);
	gb::metrics::Registry::Instance().Inc("gb_rpc_calls_total");

	call->BindCurrentExecutor();

	if (buffer && buffer->TotalCount() > 0)
		call->Call(meta, buffer);
	else
		call->Call(meta);
}

void NetworkManager::RegisterOption(std::string method, rpc_listen_fun fn)
{
	uint64_t key = MD5::MD5Hash64(method.c_str());
    std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
    // 已冻结（运行期 Lua 热重载重新注册处理器）：写时复制发布新快照并覆盖旧处理器
    if (auto* old = frozen_rpc_interface_map_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_rpc_interface_map_.load(std::memory_order_acquire);
        auto* snap = new RpcInterfaceMap(*old);
        (*snap)[key] = fn;
        frozen_rpc_interface_map_.store(snap, std::memory_order_release);
        return;
    }
	rpc_interface_map_[key] = fn;
}

void NetworkManager::UnRegister(std::string method)
{
	uint64_t key = MD5::MD5Hash64(method.c_str());
    std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
	rpc_interface_map_.erase(key);
    if (auto* old = frozen_rpc_interface_map_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_rpc_interface_map_.load(std::memory_order_acquire);
        auto* snap = new RpcInterfaceMap(*old);
        snap->erase(key);
        frozen_rpc_interface_map_.store(snap, std::memory_order_release);
    }
}

net_listen_fun NetworkManager::FindListenFunction(uint32_t type)
{
    // 快速路径：从冻结的只读映射读取——无锁
    auto* frozen = frozen_listen_map_.load(std::memory_order_acquire);
    if (frozen)
    {
        auto it = frozen->find(type);
        if (it != frozen->end())
            return it->second;
        return {};
    }
    // 回退：从可变映射读取（冻结前）
    std::lock_guard<std::mutex> lock(listen_mutex_);
    auto it = listen_function_map_.find(type);
    if (it != listen_function_map_.end())
        return it->second;
    return {};
}

rpc_listen_fun NetworkManager::FindRpcFunction(uint64_t method)
{
    // 快速路径：从冻结的只读映射读取——无锁
    auto* frozen = frozen_rpc_interface_map_.load(std::memory_order_acquire);
    if (frozen)
    {
        auto it = frozen->find(method);
        if (it != frozen->end())
            return it->second;
        return {};
    }
    // 回退：从可变映射读取（冻结前）
    std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
    auto it = rpc_interface_map_.find(method);
    if (it != rpc_interface_map_.end())
        return it->second;
    return {};
}

void NetworkManager::Dispatch(const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size)
{
    switch (meta.mode)
    {
        case MsgMode::Msg:
        {
            // 统一路由入口：根据 ServerApp::SetRouterPolicy 设定的策略自动走对应路径
            //   Stateful：按 user_unique_id 精确绑定
            //   Stateless：纯 hash 路由
            auto           executor    = router_.GetExecutor(meta.type, meta.user_unique_id);
            net_listen_fun listen_func = FindListenFunction(meta.type);
            if (!listen_func)
            {
                gb::metrics::Registry::Instance().Inc(
                    "gb_messages_dropped_total", {{"reason", "no_handler"}});
                return;
            }
            // 背压：目标 Worker 过载时投递失败，暂停来源连接并保留消息，待恢复后按顺序重投
            SubmitOrBackpressure(
                session,
                [executor, session, buffer, meta, meta_size, data_size, listen_func]() mutable -> bool {
                    return executor.Dispatch([session, buffer, meta, meta_size, data_size, listen_func]() mutable {
                        listen_func(session, buffer, meta, meta_size, data_size);
                    });
                });
            break;
        }
        case MsgMode::Request:
        {
            auto           executor  = router_.GetExecutor(meta.type, meta.user_unique_id);
            rpc_listen_fun rpc_func = FindRpcFunction(meta.method);
            if (!rpc_func)
            {
                gb::metrics::Registry::Instance().Inc(
                    "gb_messages_dropped_total", {{"reason", "no_rpc_handler"}});
                return;
            }
            // 背压：目标 Worker 过载时投递失败，暂停来源连接并保留消息，待恢复后按顺序重投
            SubmitOrBackpressure(
                session,
                [executor, session, buffer, meta, meta_size, data_size, rpc_func]() mutable -> bool {
                    return executor.Dispatch([session, buffer, meta, meta_size, data_size, rpc_func]() mutable {
                        rpc_func(session, buffer, meta, meta_size, data_size);
                    });
                });
            break;
        }
        case MsgMode::Response:
        {
            // 从64位sequence字段解码worker_index + local_seq
            SequenceId sid;
            sid.value       = meta.sequence;
            uint32_t worker_index = sid.index;
            uint32_t local_seq    = sid.seq;

            auto worker_mgr = WorkerManager::Instance();
            auto worker     = worker_mgr->GetWorker(worker_index);
            if (!worker)
            {
                gb::metrics::Registry::Instance().Inc(
                    "gb_messages_dropped_total", {{"reason", "unknown_worker"}});
                LOG_WARN("Response for unknown worker index: {}", worker_index);
                return;
            }

            // 背压：目标 Worker 过载时暂停来源连接并保留响应，待恢复后重投（调用方另有超时兜底）
            SubmitOrBackpressure(
                session,
                [worker, session, buffer, meta, meta_size, data_size, local_seq]() mutable -> bool {
                    if (worker->IsOverloaded())
                        return false;
                    return worker->Post([session, buffer, meta, meta_size, data_size, local_seq, worker]() mutable {
                        auto call = worker->TakePendingRpc(local_seq);
                        if (call)
                            call->Done(session, buffer, meta, meta_size, data_size);
                    });
                });
            break;
        }
        default:
            break;
    }
}

void NetworkManager::SubmitOrBackpressure(const SessionPtr& session, RetryFn attempt)
{
    if (!attempt)
        return;
    if (attempt())
        return;
    if (!session)
        return;

    // 投递失败：暂停来源连接接收，并把本次消息挂在会话的滞留队列头部之后
    // 同一会话后续到达的消息（同一次读回调中拆出的多条）也按序追加
    session->PauseReceive();
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(bp_mutex_);
        auto& pending = paused_sessions_[session];
        first = pending.empty();
        pending.push_back(std::move(attempt));
        gb::metrics::Registry::Instance().SetGauge(
            "gb_backpressure_paused_sessions", static_cast<double>(paused_sessions_.size()));
        if (first)
            LOG_WARN("Backpressure: session paused with pending message, paused count: {}", paused_sessions_.size());
    }
}

void NetworkManager::PauseSession(const SessionPtr& session)
{
    if (!session)
        return;
    // 暂停接收：读配额归零，TCP 层背压传导回客户端（客户端感知延迟后主动降速）
    session->PauseReceive();
    {
        std::lock_guard<std::mutex> lock(bp_mutex_);
        auto [it, inserted] = paused_sessions_.try_emplace(session);
        gb::metrics::Registry::Instance().SetGauge(
            "gb_backpressure_paused_sessions", static_cast<double>(paused_sessions_.size()));
        if (inserted)
            LOG_WARN("Backpressure: session paused, paused count: {}", paused_sessions_.size());
    }
}

void NetworkManager::ResumeBackpressuredSessions()
{
    // 持锁遍历：重投期间若仍过载则留在表中保持暂停；全部重投成功才恢复连接
    // 重投只调用 Worker 投递接口（不回调 IO 线程），持锁不会与 PauseSession 形成死锁
    std::lock_guard<std::mutex> lock(bp_mutex_);
    if (paused_sessions_.empty())
    {
        gb::metrics::Registry::Instance().SetGauge("gb_backpressure_paused_sessions", 0);
        return;
    }

    size_t resumed = 0;
    for (auto it = paused_sessions_.begin(); it != paused_sessions_.end();)
    {
        auto&    session = it->first;
        auto&    pending = it->second;
        size_t   idx     = 0;
        // 按原顺序逐条重投：任一失败即停止本轮，剩余消息下一轮继续
        while (idx < pending.size() && pending[idx]())
            ++idx;

        if (idx == pending.size())
        {
            auto session_copy = session;
            it = paused_sessions_.erase(it);
            session_copy->ResumeReceive();
            ++resumed;
        }
        else
        {
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(idx));
            ++it;
        }
    }
    gb::metrics::Registry::Instance().SetGauge(
        "gb_backpressure_paused_sessions", static_cast<double>(paused_sessions_.size()));
    if (resumed > 0)
        LOG_INFO("Backpressure released: {} session(s) resumed, {} still pending", resumed, paused_sessions_.size());
}

void NetworkManager::Freeze()
{
    // 对可变映射创建冻结快照
    // 此后，所有读取都通过原子指针进行——无锁
    // 两个映射只分配一次，永不释放（有意为之）
    // Freeze()之后的修改被静默忽略（写入可变映射，但
    // 读取只看到冻结版本）
    auto* listen_snapshot = new ListenMap();
    auto* rpc_snapshot    = new RpcInterfaceMap();
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        *listen_snapshot = listen_function_map_;
        listen_function_map_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
        *rpc_snapshot = rpc_interface_map_;
        rpc_interface_map_.clear();
    }
    frozen_listen_map_.store(listen_snapshot, std::memory_order_release);
    frozen_rpc_interface_map_.store(rpc_snapshot, std::memory_order_release);
    router_.Freeze();
    LOG_INFO("NetworkManager frozen: {} listeners, {} RPC methods",
             listen_snapshot->size(), rpc_snapshot->size());
}

NetworkManager::~NetworkManager()
{
    delete frozen_listen_map_.load();
    delete frozen_rpc_interface_map_.load();
}

void NetworkManager::OnReceiveCall(const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size)
{
    gb::Meta meta;
    if (!ReadMeta(buffer.get(), meta, meta_size))
    {
        gb::metrics::Registry::Instance().Inc(
            "gb_messages_dropped_total", {{"reason", "invalid_meta"}});
        LOG_ERROR("read meta failed! meta_size={}", meta_size);
        if (session)
            session->ShutDown();
        return;
    }
	Dispatch(session, buffer, meta, meta_size, data_size);
}

NAMESPACE_END
