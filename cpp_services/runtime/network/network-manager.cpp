module;

#include <source_location>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <mutex>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <array>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <tuple>
#include <type_traits>
#include <functional>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <coroutine>
#include <optional>
module gb.runtime.network;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
namespace gb {size_t NetworkManager::CurrentWorkerSlot()
{
    auto cur = WorkerManager::Instance()->GetCurWorker();
    if (!cur)
        return 0;
    const uint32_t idx = cur->GetIndex();
    return idx < kMaxWorkerSlots ? idx : 0;
}

net_listen_fun NetworkManager::LookupListen(const std::array<ListenMap, kMaxWorkerSlots>& maps,
                                            size_t worker_index, uint32_t type)
{
    const size_t slot = worker_index < kMaxWorkerSlots ? worker_index : 0;
    auto         it   = maps[slot].find(type);
    if (it != maps[slot].end())
        return it->second;
    if (slot != 0)
    {
        it = maps[0].find(type);
        if (it != maps[0].end())
            return it->second;
    }
    return {};
}

rpc_listen_fun NetworkManager::LookupRpc(const std::array<RpcInterfaceMap, kMaxWorkerSlots>& maps,
                                         size_t worker_index, uint64_t method)
{
    const size_t slot = worker_index < kMaxWorkerSlots ? worker_index : 0;
    auto         it   = maps[slot].find(method);
    if (it != maps[slot].end())
        return it->second;
    if (slot != 0)
    {
        it = maps[0].find(method);
        if (it != maps[0].end())
            return it->second;
    }
    return {};
}

void NetworkManager::Init(HandleInterface* handleInterface)
{
	if (!handleInterface)
	{
        gb::log::Error(std::source_location::current(), "handle interface is nullptr");
        return;
	}
    handleInterface->SetReceivedCallBack([this](const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size) {
		OnReceiveCall(session, buffer, meta_size, data_size);
	});
	
}

void NetworkManager::UnListen(uint32_t type, std::string signal, int level)
{
    const size_t slot = CurrentWorkerSlot();
    uint32_t     key  = type;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        listen_function_maps_[slot].erase(key);
    }
    // 冻结后热重载：写时复制发布新快照（删除当前 Worker 槽位的监听项）
    if (auto* old = frozen_listen_tables_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_listen_tables_.load(std::memory_order_acquire);
        auto* snap = new FrozenListenTables(*old);
        snap->by_worker[slot].erase(key);
        frozen_listen_tables_.store(snap, std::memory_order_release);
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
    uint64_t     key  = type;
    const size_t slot = CurrentWorkerSlot();
    // 已冻结（运行期 Lua 热重载重新注册处理器）：写时复制发布新的只读快照
    if (auto* old = frozen_listen_tables_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_listen_tables_.load(std::memory_order_acquire);
        auto* snap = new FrozenListenTables(*old);
        snap->by_worker[slot][key] = f;
        frozen_listen_tables_.store(snap, std::memory_order_release);
        return;
    }
    std::lock_guard<std::mutex> lock(listen_mutex_);
    listen_function_maps_[slot][key] = f;
}

void NetworkManager::CallImpl(RpcCallPtr call, std::string method, uint64_t id, sol::variadic_args& args)
{
	if (!call)
		return;
	gb::Meta meta;
	uint64_t method_key = gb::md5::MD5Hash64(method.c_str());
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
		gb::log::Error(std::source_location::current(), "RPC call must be made from a worker thread");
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
	gb::metrics::Metrics::Instance().Rpc().OnCallStarted();

	call->BindCurrentExecutor();

	if (buffer && buffer->TotalCount() > 0)
		call->Call(meta, buffer);
	else
		call->Call(meta);
}

void NetworkManager::RegisterOption(std::string method, rpc_listen_fun fn)
{
	uint64_t key = gb::md5::MD5Hash64(method.c_str());
    const size_t slot = CurrentWorkerSlot();
    // 已冻结（运行期 Lua 热重载重新注册处理器）：写时复制发布新快照并覆盖旧处理器
    if (auto* old = frozen_rpc_tables_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_rpc_tables_.load(std::memory_order_acquire);
        auto* snap = new FrozenRpcTables(*old);
        snap->by_worker[slot][key] = fn;
        frozen_rpc_tables_.store(snap, std::memory_order_release);
        return;
    }
    std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
    rpc_interface_maps_[slot][key] = fn;
}

void NetworkManager::UnRegister(std::string method)
{
	uint64_t key = gb::md5::MD5Hash64(method.c_str());
    const size_t slot = CurrentWorkerSlot();
    {
        std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
        rpc_interface_maps_[slot].erase(key);
    }
    if (auto* old = frozen_rpc_tables_.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> flock(frozen_mutex_);
        old = frozen_rpc_tables_.load(std::memory_order_acquire);
        auto* snap = new FrozenRpcTables(*old);
        snap->by_worker[slot].erase(key);
        frozen_rpc_tables_.store(snap, std::memory_order_release);
    }
}

net_listen_fun NetworkManager::FindListenFunction(uint32_t type)
{
    return FindListenFunction(CurrentWorkerSlot(), type);
}

net_listen_fun NetworkManager::FindListenFunction(size_t worker_index, uint32_t type)
{
    // 快速路径：从冻结的只读映射读取——无锁
    if (auto* frozen = frozen_listen_tables_.load(std::memory_order_acquire))
        return LookupListen(frozen->by_worker, worker_index, type);
    // 回退：冻结前走锁
    std::lock_guard<std::mutex> lock(listen_mutex_);
    return LookupListen(listen_function_maps_, worker_index, type);
}

rpc_listen_fun NetworkManager::FindRpcFunction(uint64_t method)
{
    return FindRpcFunction(CurrentWorkerSlot(), method);
}

rpc_listen_fun NetworkManager::FindRpcFunction(size_t worker_index, uint64_t method)
{
    // 快速路径：从冻结的只读映射读取——无锁
    if (auto* frozen = frozen_rpc_tables_.load(std::memory_order_acquire))
        return LookupRpc(frozen->by_worker, worker_index, method);
    // 回退：冻结前走锁
    std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
    return LookupRpc(rpc_interface_maps_, worker_index, method);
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
            // 先解析目标 Worker 下标，再取该 Worker 自己的处理器（未注册回退主线程槽位）
            const size_t target_worker = router_.ResolveWorkerIndex(meta.type, meta.user_unique_id);
            if (target_worker == Router::kInvalidWorkerIndex)
            {
                gb::metrics::Metrics::Instance().Messages().OnDropped("no_worker");
                return;
            }
            auto           executor    = router_.GetExecutor(meta.type, meta.user_unique_id);
            net_listen_fun listen_func = FindListenFunction(target_worker, meta.type);
            if (!listen_func)
            {
                gb::metrics::Metrics::Instance().Messages().OnDropped("no_handler");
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
            const size_t target_worker = router_.ResolveWorkerIndex(meta.type, meta.user_unique_id);
            if (target_worker == Router::kInvalidWorkerIndex)
            {
                gb::metrics::Metrics::Instance().Messages().OnDropped("no_worker");
                return;
            }
            auto           executor  = router_.GetExecutor(meta.type, meta.user_unique_id);
            rpc_listen_fun rpc_func  = FindRpcFunction(target_worker, meta.method);
            if (!rpc_func)
            {
                gb::metrics::Metrics::Instance().Messages().OnDropped("no_rpc_handler");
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
                gb::metrics::Metrics::Instance().Messages().OnDropped("unknown_worker");
                gb::log::Warn(std::source_location::current(), "Response for unknown worker index: {}", worker_index);
                return;
            }

            // 背压：目标 Worker 过载时暂停来源连接并保留响应，待恢复后重投（调用方另有超时兜底）
            SubmitOrBackpressure(
                session,
                [worker, session, buffer, meta, meta_size, data_size, local_seq]() mutable -> bool {
                    if (worker->IsOverloaded())
                        return false;
                    return worker->Post([session, buffer, meta, meta_size, data_size, local_seq, worker]() mutable {
                        auto call = std::static_pointer_cast<RpcCall>(worker->TakePendingRpc(local_seq));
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
        gb::metrics::Metrics::Instance().Backpressure().SetPausedSessions(paused_sessions_.size());
        if (first)
            gb::log::Warn(std::source_location::current(), "Backpressure: session paused with pending message, paused count: {}", paused_sessions_.size());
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
        gb::metrics::Metrics::Instance().Backpressure().SetPausedSessions(paused_sessions_.size());
        if (inserted)
            gb::log::Warn(std::source_location::current(), "Backpressure: session paused, paused count: {}", paused_sessions_.size());
    }
}

void NetworkManager::ResumeBackpressuredSessions()
{
    // 持锁遍历：重投期间若仍过载则留在表中保持暂停；全部重投成功才恢复连接
    // 重投只调用 Worker 投递接口（不回调 IO 线程），持锁不会与 PauseSession 形成死锁
    std::lock_guard<std::mutex> lock(bp_mutex_);
    if (paused_sessions_.empty())
    {
        gb::metrics::Metrics::Instance().Backpressure().SetPausedSessions(0);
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
    gb::metrics::Metrics::Instance().Backpressure().SetPausedSessions(paused_sessions_.size());
    if (resumed > 0)
        gb::log::Info(std::source_location::current(), "Backpressure released: {} session(s) resumed, {} still pending", resumed, paused_sessions_.size());
}

void NetworkManager::Freeze()
{
    // 为每个 Worker 槽位创建只读快照（此后读取走原子指针无锁路径）。
    // 旧快照有意不释放（并发读端可能仍在引用）；Freeze 后热重载通过写时复制发布新快照。
    auto* listen_snapshot = new FrozenListenTables();
    auto* rpc_snapshot    = new FrozenRpcTables();
    size_t listeners = 0, rpc_methods = 0;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        listen_snapshot->by_worker = listen_function_maps_;
        for (auto& m : listen_function_maps_)
        {
            listeners += m.size();
            m.clear();
        }
    }
    {
        std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
        rpc_snapshot->by_worker = rpc_interface_maps_;
        for (auto& m : rpc_interface_maps_)
        {
            rpc_methods += m.size();
            m.clear();
        }
    }
    frozen_listen_tables_.store(listen_snapshot, std::memory_order_release);
    frozen_rpc_tables_.store(rpc_snapshot, std::memory_order_release);
    router_.Freeze();
    gb::log::Info(std::source_location::current(), "NetworkManager frozen: {} listeners, {} RPC methods (per-worker tables)",
             listeners, rpc_methods);
}

void NetworkManager::ClearLuaRegistrations()
{
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        for (auto& m : listen_function_maps_)
            m.clear();
    }
    {
        std::lock_guard<std::mutex> lock(rpc_interface_mutex_);
        for (auto& m : rpc_interface_maps_)
            m.clear();
    }
    // 冻结快照持有 Freeze 之前登记的全部 Lua 函数；必须在 Lua state 仍存活时释放，
    // 之后本函数与析构函数看到的都是 nullptr（delete nullptr 安全）。
    std::lock_guard<std::mutex> flock(frozen_mutex_);
    delete frozen_listen_tables_.exchange(nullptr, std::memory_order_acq_rel);
    delete frozen_rpc_tables_.exchange(nullptr, std::memory_order_acq_rel);
}

NetworkManager::~NetworkManager()
{
    delete frozen_listen_tables_.load();
    delete frozen_rpc_tables_.load();
}

void NetworkManager::OnReceiveCall(const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size)
{
    gb::Meta meta;
    if (!ReadMeta(buffer.get(), meta, meta_size))
    {
        gb::metrics::Metrics::Instance().Messages().OnDropped("invalid_meta");
        gb::log::Error(std::source_location::current(), "read meta failed! meta_size={}", meta_size);
        if (session)
            session->ShutDown();
        return;
    }
    if (!gb::IsSupportedCompressType(static_cast<int8_t>(meta.compress_type)))
    {
        // 非法压缩类型直接丢弃：后续解码工厂会返回空指针，绝不能继续解析
        gb::metrics::Metrics::Instance().Messages().OnDropped("invalid_compress_type");
        gb::log::Warn(std::source_location::current(), "drop message with invalid compress_type={} type={} uid={}",
                      static_cast<int>(meta.compress_type), meta.type, meta.user_unique_id);
        return;
    }
	Dispatch(session, buffer, meta, meta_size, data_size);
}

}

namespace gb
{
net_listen_fun NetFunctionaTraits<sol::function, sol::function>::make(sol::function fn, std::string_view protoName)
{
        sol::function main_func = BridgeCallback(std::move(fn));
        lua_State*    lstate    = main_func.lua_state();
        return [lstate, func = std::move(main_func), proto = std::string(protoName)](const SessionPtr& session, const ReadBufferPtr& buffer, Meta& meta, int meta_size, int64_t data_size) {
            if (proto.empty())
            {
                func(session);
                return;
            }
            int             top = lua_gettop(lstate);
            sol::state_view lua_view(lstate);
            auto            create_msg = lua_view["create_msg"];

            if (!create_msg.valid())
            {
                lua_settop(lstate, top);
                return;
            }

            sol::object                lua_messgae = create_msg(proto);
            google::protobuf::Message* msg         = lua_messgae.as<google::protobuf::Message*>();
            if (!msg)
            {
                lua_settop(lstate, top);
                return;
            }
            if (meta.compress_type == CompressType::CompressTypeNone)
            {
                if (msg->ParsePartialFromZeroCopyStream(buffer.get()))
                    func(session, lua_messgae);
            }
            else
            {
                std::shared_ptr<AbstractCompressedInputStream> is(get_compressed_input_stream(buffer.get(), meta.compress_type));
                if (is && msg->ParsePartialFromZeroCopyStream(is.get()))
                    func(session, lua_messgae);
            }
            lua_settop(lstate, top);
        };
    }
} // namespace gb
