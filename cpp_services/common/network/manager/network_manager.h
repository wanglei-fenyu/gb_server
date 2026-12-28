#pragma once 
#include "define/def.h"
#include "define/define.h"
#include "network/io/session.h"
#include "network/rpc/function.hpp"
#include "log/log.h"
#include "network/rpc/rpc_call.h"
#include "network/rpc/rpc_reply.h"
#include "network/rpc/rpc_function.hpp"
#include "network/io/message_meta.h"
#include "network/io/io_service_pool.h"
#include "network/io/server.h"
#include "buffer/buffer.h"
#include "misc/md5.hpp"
#include "network/rpc/executor.h"
#include "misc/singleton.h"
#include "network/router/router.h"
#include "worker/sharding.h"
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

NAMESPACE_BEGIN(gb)

class NetworkManager : public Singleton<NetworkManager>
{
public:
	NetworkManager() = default;
	~NetworkManager();

	NetworkManager(const NetworkManager&) = delete;
	NetworkManager& operator=(const NetworkManager&) = delete;
public:
	using ListenMap = typename std::unordered_map<uint32_t, net_listen_fun>;
	using RpcInterfaceMap = typename std::map<uint64_t, rpc_listen_fun>;


	void Init(HandleInterface* handleInterface);

	void Send(Session* session, uint32_t type, uint64_t id, google::protobuf::Message& msg);
	void Send(std::shared_ptr<Session> session, uint32_t type, uint64_t id, google::protobuf::Message& msg);

	void Send(Session* session, const Meta& meta, google::protobuf::Message& msg);
	void Send(std::shared_ptr<Session> session, const Meta& meta, google::protobuf::Message& msg);

	void ListenOption(uint32_t type, net_listen_fun f, std::string protoName);

	template <typename F>
	void Listen(uint32_t type, F f, std::string protoName = "")
	{
		net_listen_fun func;
		if constexpr (std::is_same_v<std::decay_t<F>, sol::function>)
			func = NetFunctionaTraits<sol::function>::make(f, protoName);
		else
			func = MakeNetHandler(std::move(f));
		ListenOption(type, std::move(func), protoName);
	}

	void UnListen(uint32_t type, std::string signal, int level = 0);

	virtual void Dispatch(const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size);

	void CallImpl(RpcCallPtr call, std::string method, uint64_t id, sol::variadic_args& args);
	void CallImpl(gb::Meta& meta, RpcCallPtr call, const ReadBufferPtr buffer = nullptr);

	template<typename ...Args>
	void Call(RpcCallPtr call, std::string method, uint64_t id = 0, Args&&... args)
	{
		if (!call)
			return;
		Meta meta;
		uint64_t method_key = MD5::MD5Hash64(method.c_str());
		meta.method = method_key;
		meta.mode = MsgMode::Request;
		meta.user_unique_id = id;
		// sequence和call->SetId在CallImpl(Meta&, RpcCallPtr, ReadBufferPtr)内部处理
		// 用于将worker_index + local_seq编码到64位sequence字段中
		if constexpr (sizeof...(args) > 0)
		{
			std::vector<uint8_t> data = gb::msgpack::pack<Args...>(std::forward<Args>(args)...);
			WriteBuffer          write_buffer;
			write_buffer.Append((const char*)data.data(), data.size());
			ReadBufferPtr read_buffer(new ReadBuffer());
			write_buffer.SwapOut(read_buffer.get());
			CallImpl(meta, call, read_buffer);
		}
		else
		{
			CallImpl(meta, call);
		}
	}

	template<typename ...Args>
	void Call(RpcCallPtr call, Meta meta, Args&&... args)
	{
		if (!call)
			return;
		meta.mode = MsgMode::Request;
		if constexpr (sizeof...(args) > 0)
		{
			std::vector<uint8_t> data = gb::msgpack::pack<Args...>(std::forward<Args>(args)...);
			WriteBuffer          write_buffer;
			write_buffer.Append((const char*)data.data(), data.size());
			ReadBufferPtr read_buffer(new ReadBuffer());
			write_buffer.SwapOut(read_buffer.get());
			CallImpl(meta, call, read_buffer);
		}
		else
		{
			CallImpl(meta, call);
		}
	}

	void RegisterOption(std::string method, rpc_listen_fun fn);

	template<typename F>
	void Register(std::string method, F fn)
	{
		rpc_listen_fun func;
		if constexpr (std::is_same_v<std::decay_t<F>, sol::function>)
		{
			auto lua_state = fn.lua_state();
			sol::state_view lua_view(lua_state);
			sol::state* state = (sol::state*)&lua_view;
			func = RpcFunctionaTraits<sol::function>::make(state, fn);
		}
		else
		{
			func = MakeRpcHandler(std::move(fn));
		}
		RegisterOption(method, func);
	}

	void UnRegister(std::string method);
	void OnReceiveCall(const SessionPtr& session, const ReadBufferPtr& buffer, int meta_size, int64_t data_size);
    Router& GetRouter() { return router_; }

    /// 冻结所有处理器映射为只读原子快照
    /// 必须在所有Worker的InitLua()和所有Register/Listen调用之后调用
    /// 但必须在任何网络消息分发之前调用（正常流程中）
    /// 调用Freeze()后，FindListenFunction和FindRpcFunction变为无锁
    void Freeze();

    /// 测试收尾：在 Lua state 仍存活时释放处理器表与冻结快照里的 Lua 函数引用。
    /// 快照由 Freeze/UnListen 写时复制发布，进程静态析构时析构会访问已销毁的 lua_State。
    void ClearLuaRegistrations();

public:
    /// 按当前线程所属 Worker 槽位查找（主线程/无归属为 0）。
    net_listen_fun FindListenFunction(uint32_t type);
    rpc_listen_fun FindRpcFunction(uint64_t method);

    /// 按目标 Worker 下标查找：先查该 Worker 自己的处理器表，未注册再回退
    /// 主线程槽位（0，全局/兼容处理器）。消息由 Router 选定 Worker 后调用。
    net_listen_fun FindListenFunction(size_t worker_index, uint32_t type);
    rpc_listen_fun FindRpcFunction(size_t worker_index, uint64_t method);

    /// 背压：暂停来源连接的接收（读配额归零，背压传导回 TCP 层）
    /// 由 Dispatch 投递失败时调用（IO 线程），线程安全
    void PauseSession(const SessionPtr& session);

    /// 背压：恢复所有被暂停的连接接收（读配额复位 + 重新拉起读链）
    /// 由 Worker 过载恢复回调调用（Worker 帧循环），线程安全
    void ResumeBackpressuredSessions();

private:
    /// 一次投递尝试：成功返回 true；返回 false 时由调用方保留并在恢复后重投
    using RetryFn = std::function<bool()>;

    /// 尝试投递，失败则暂停连接并把消息挂在背压队列，避免静默丢包
    void SubmitOrBackpressure(const SessionPtr& session, RetryFn attempt);

    /// 当前线程所属 Worker 槽位：0 = 主线程，1..N = Normal Worker（越界归 0）。
    static size_t CurrentWorkerSlot();

    struct FrozenListenTables
    {
        std::array<ListenMap, kMaxWorkerSlots> by_worker;
    };
    struct FrozenRpcTables
    {
        std::array<RpcInterfaceMap, kMaxWorkerSlots> by_worker;
    };
    static net_listen_fun LookupListen(const std::array<ListenMap, kMaxWorkerSlots>& maps,
                                       size_t worker_index, uint32_t type);
    static rpc_listen_fun LookupRpc(const std::array<RpcInterfaceMap, kMaxWorkerSlots>& maps,
                                   size_t worker_index, uint64_t method);

	Router router_;
    /// 每 Worker 槽位一份处理器表（注册时按当前线程所属 Worker 归位；
    /// 槽位 0 为主线程表，也作为所有 Worker 的兜底全局表）。
    std::array<ListenMap, kMaxWorkerSlots> listen_function_maps_{};
    std::array<RpcInterfaceMap, kMaxWorkerSlots> rpc_interface_maps_{};
    std::mutex listen_mutex_;
    std::mutex rpc_interface_mutex_;

    /// 冻结的只读快照——由 Freeze() 填充；Lua 热重载后通过写时复制发布新快照
    /// 生命周期：旧快照不释放（有意为之——读端无锁，避免并发读悬空）
    std::atomic<const FrozenListenTables*> frozen_listen_tables_{nullptr};
    std::atomic<const FrozenRpcTables*>    frozen_rpc_tables_{nullptr};
    /// 热重载更新冻结快照时的串行化锁（锁顺序：listen/rpc 映射锁 -> frozen_mutex_）
    mutable std::mutex frozen_mutex_;

    /// 背压：因目标 Worker 过载而被暂停接收的连接 -> 按原顺序滞留待重投的消息
    /// 写侧：IO 线程（PauseSession / SubmitOrBackpressure）；读侧：Worker 帧循环
    std::mutex bp_mutex_;
    std::unordered_map<SessionPtr, std::vector<RetryFn>> paused_sessions_;

};

NAMESPACE_END

#include "network/rpc/rpc_coro.h"
