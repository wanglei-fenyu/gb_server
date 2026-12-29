// ============================================================================
// gb.runtime.network — 头文件合并模块（S7）
// 源：common/network/rpc/rpc_function_help.h, common/network/rpc/rpc_reply.h, common/network/rpc/register_rpc.h, common/network/rpc/function.hpp, common/network/rpc/rpc_function.hpp, common/network/rpc/rpc_timer_pool.h, common/network/rpc/rpc_call.h, common/network/rpc/rpc_threadlocal.h, common/network/manager/network_manager.h, common/network/rpc/rpc_coro.h
// ============================================================================
module;
#include <cstddef>
#include <map>
#include <string_view>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <utility>
#include <memory>
#include <functional>
#include <vector>
#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <array>
#include <mutex>
#include <unordered_set>
#include <coroutine>
#include <optional>

export module gb.runtime.network;
export import gb.base.buffer;
export import gb.base.define;
export import gb.base.log;
export import gb.base.misc;
export import gb.base.msgpack;
export import gb.net.base;
export import gb.net.io;
export import gb.runtime.router;
export import gb.runtime.worker;
export import gb.script.core;
export import gb.base.proto_fwd;
export {
namespace gb
{
	void GetMsgData(Meta& meta, ReadBufferPtr buffer, int meta_size, int64_t data_size, std::string& out_s);

	// ---------------------------------------------------------------------------
	// function_traits — 从任意可调用对象中提取退化后的参数类型
	// ---------------------------------------------------------------------------
	template <typename F>
	struct function_traits : function_traits<decltype(&std::decay_t<F>::operator())> {};

	template <typename R, typename... Args>
	struct function_traits<R (*)(Args...)>
	{
		using args_tuple = std::tuple<std::decay_t<Args>...>;
		static constexpr std::size_t arity = sizeof...(Args);
	};

	template <typename R, typename C, typename... Args>
	struct function_traits<R (C::*)(Args...)> : function_traits<R (*)(Args...)>
	{
	};

	template <typename R, typename C, typename... Args>
	struct function_traits<R (C::*)(Args...) const> : function_traits<R (*)(Args...)>
	{
	};


	// MSVC 在模块接口中实例化模板时，会提前求值 if constexpr 分支顶层的 using 别名，
	// 导致 N<3 时 tuple_element_t<2> 越界；用带边界判断的别名安全返回 void。
	template <typename Tuple, std::size_t I, bool = (I < std::tuple_size_v<Tuple>)>
	struct tuple_elem_or_void
	{
		using type = void;
	};
	template <typename Tuple, std::size_t I>
	struct tuple_elem_or_void<Tuple, I, true>
	{
		using type = std::tuple_element_t<I, Tuple>;
	};
	template <typename Tuple, std::size_t I>
	using tuple_elem_or_void_t = typename tuple_elem_or_void<Tuple, I>::type;

	// ---------------------------------------------------------------------------
	// tuple_tail_t<Skip, Tuple> — 跳过前Skip个元素的子元组
	// ---------------------------------------------------------------------------
	namespace detail
	{
		template <std::size_t Skip, typename Tuple, std::size_t... Is>
		auto tuple_tail_impl(std::index_sequence<Is...>)
			-> std::tuple<std::tuple_element_t<Skip + Is, Tuple>...>;
	} // namespace detail

	template <std::size_t Skip, typename Tuple>
	using tuple_tail_t = decltype(detail::tuple_tail_impl<Skip, Tuple>(
		std::make_index_sequence<std::tuple_size_v<Tuple> - Skip>{}));

}

namespace gb
{


class RpcReply : public std::enable_shared_from_this<RpcReply>
{
public:
    RpcReply(Meta& meta, const std::shared_ptr<Session>& session);
    RpcReply(Meta&& meta, const std::shared_ptr<Session>& session);
    void                            Send(const std::vector<uint8_t>& data);
    const std::shared_ptr<Session>& GetSession() const;
    bool                            Valid() const;
    
    void Invoke();
    template <typename... Args>
    void Invoke(Args&&... args);

    void Invoke(sol::variadic_args args);

    Meta& GetMeta();

private:
    Meta              meta_;
    std::shared_ptr<Session> session_;
};

template <typename... Args>
inline void RpcReply::Invoke(Args&&... args)
{
    if (!Valid())
        return;

    std::vector<uint8_t> data = gb::msgpack::pack<Args&&...>(std::forward<Args>(args)...);
    Send(data);
}

} // namespace gb

namespace gb {/// 把 sol::function 从协程的 lua_State 迁移到 Worker 的主 lua_State。
/// 防止协程内捕获的回调稍后在 Worker 线程触发时产生冲突
/// （coroutine.yield/resume 不兼容）。
/// 与 register_redis.cpp 中 redis 的 LuaCbBridge 模式互为镜像。
inline sol::function BridgeCallback(sol::function func)
{
    auto worker = WorkerManager::Instance()->GetCurWorker();
    if (!worker)
        return func;
    lua_State* main_L = worker->GetScript()->lua_state();
    lua_State* cb_L   = func.lua_state();
    if (!main_L || !cb_L || main_L == cb_L)
        return func;
    func.push();
    lua_xmove(cb_L, main_L, 1);
    sol::function main_func(main_L, lua_gettop(main_L));
    lua_pop(main_L, 1);
    return main_func;
}

/// 注册 RPC Lua 绑定（net.Register、net.Call、RpcCall、RpcReply、net.Await）。
/// 必须在 register_net() 创建全局 "net" 表之后调用。
void RegisterRpcLua(std::shared_ptr<Script>& scriptPtr);

}

namespace gb
{


//监听函数类型
typedef std::function<void(const SessionPtr& session, const ReadBufferPtr& buffer, Meta& meta, int meta_size, int64_t data_size)> net_listen_fun;


// ---------------------------------------------------------------------------
// MakeNetHandler — 统一的网络消息处理器工厂
//
// 支持0、1或2个参数的可调用对象：
//   — 0个参数                     : fn()
//   — (SessionPtr)                 : fn(session)          — 仅会话
//   — (ProtoMsg)                   : fn(msg)              — 带压缩解析
//   — (SessionPtr, ProtoMsg)       : fn(session, msg) — 带压缩解析
//   — (ProtoMsg0, ProtoMsg1)       : fn(meta, msg0)   — 带压缩解析
// ---------------------------------------------------------------------------
template <typename F>
net_listen_fun MakeNetHandler(F fn)
{
    using ArgsTuple         = typename function_traits<std::decay_t<F>>::args_tuple;
    constexpr std::size_t N = std::tuple_size_v<ArgsTuple>;

    return [fn](const SessionPtr& session, const ReadBufferPtr& buffer, Meta& meta, int meta_size, int64_t data_size) mutable -> void {
        if constexpr (N == 0)
        {
            fn();
        }
        else if constexpr (N == 1)
        {
            using P0 = tuple_elem_or_void_t<ArgsTuple, 0>;
            if constexpr (std::is_same_v<P0, std::shared_ptr<Session>>)
            {
                fn(session);
            }
            else if constexpr (std::is_base_of_v<google::protobuf::Message, P0>)
            {
                P0 p0;
                if (meta.compress_type == CompressType::CompressTypeNone)
                {
                    if (p0.ParsePartialFromZeroCopyStream(buffer.get()))
                        fn(p0);
                }
                else
                {
                    std::shared_ptr<AbstractCompressedInputStream> is(gb::get_compressed_input_stream(buffer.get(), meta.compress_type));
                    if (p0.ParsePartialFromZeroCopyStream(is.get()))
                        fn(p0);
                }
            }
        }
        else if constexpr (N == 2)
        {
            using P0 = tuple_elem_or_void_t<ArgsTuple, 0>;
            using P1 = tuple_elem_or_void_t<ArgsTuple, 1>;
            if constexpr (std::is_same_v<P0, std::shared_ptr<Session>> && std::is_base_of_v<google::protobuf::Message, P1>)
            {
                P1 p1;
                if (meta.compress_type == CompressType::CompressTypeNone)
                {
                    if (p1.ParsePartialFromZeroCopyStream(buffer.get()))
                        fn(session, std::move(p1));
                }
                else
                {
                    std::shared_ptr<AbstractCompressedInputStream> is(gb::get_compressed_input_stream(buffer.get(), meta.compress_type));
                    if (p1.ParsePartialFromZeroCopyStream(is.get()))
                        fn(session, std::move(p1));
                }
            }
            else if constexpr (std::is_base_of_v<google::protobuf::Message, P0> && std::is_base_of_v<google::protobuf::Message, P1>)
            {
                P0 p0;
                if (meta.compress_type == CompressType::CompressTypeNone)
                {
                    if (p0.ParsePartialFromZeroCopyStream(buffer.get()))
                        fn(meta, std::move(p0));
                }
                else
                {
                    std::shared_ptr<AbstractCompressedInputStream> is(get_compressed_input_stream(buffer.get(), meta.compress_type));
                    if (p0.ParsePartialFromZeroCopyStream(is.get()))
                        fn(meta, std::move(p0));
                }
            }
        }
        else if constexpr (N == 3)
        {
            using P0 = tuple_elem_or_void_t<ArgsTuple, 0>;
            using P1 = tuple_elem_or_void_t<ArgsTuple, 1>;
            using P2 = tuple_elem_or_void_t<ArgsTuple, 2>;
            // fn(meta, session, proto)：需要同时拿会话与上下文 uid（如校验 meta 与消息体一致）
            if constexpr (std::is_same_v<P0, Meta> &&
                          std::is_same_v<P1, std::shared_ptr<Session>> &&
                          std::is_base_of_v<google::protobuf::Message, P2>)
            {
                P2 p2;
                if (meta.compress_type == CompressType::CompressTypeNone)
                {
                    if (p2.ParsePartialFromZeroCopyStream(buffer.get()))
                        fn(meta, session, std::move(p2));
                }
                else
                {
                    std::shared_ptr<AbstractCompressedInputStream> is(get_compressed_input_stream(buffer.get(), meta.compress_type));
                    if (p2.ParsePartialFromZeroCopyStream(is.get()))
                        fn(meta, session, std::move(p2));
                }
            }
        }
    };
}


// ---------------------------------------------------------------------------
// NetFunctionaTraits — 仅保留用于 sol::function (Lua) 的特化
// ---------------------------------------------------------------------------
template <class Fn, class F = Fn>
struct NetFunctionaTraits
{
    static net_listen_fun make(F fn)
    {
        return nullptr;
    }
};

template <>
struct NetFunctionaTraits<sol::function, sol::function>
{
    // 定义在 network_manager.cpp（实现单元有完整 protobuf Message 定义，
    // 避免接口单元对前置声明类型做非依赖成员调用 / 引入 message.h 触发 MSVC C1001）。
    static net_listen_fun make(sol::function fn, std::string_view protoName);
};


template <typename T>
class HasInvokeOperator
{
    typedef char yes;
    typedef struct
    {
        char a[2];
    } no;
    template <typename TT>
    static yes HasFunc(decltype(&TT::operator()));
    template <typename TT>
    static no HasFunc(...);

public:
    static const bool value = sizeof(HasFunc<T>(nullptr)) == sizeof(yes);
};


// ---------------------------------------------------------------------------
// ServerLambdaFunc — 向后兼容的辅助函数，委托给 MakeNetHandler
// ---------------------------------------------------------------------------
template <typename T, typename F>
net_listen_fun ServerLambdaFunc(T lambda, F)
{
    return MakeNetHandler(std::move(lambda));
}

} // namespace gb

namespace gb
{


typedef std::function<void(const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size)> rpc_listen_fun;


// ---------------------------------------------------------------------------
// msgpack_unpack_tuple<Tuple>(data, size) — 通过msgpack解包元组
// ---------------------------------------------------------------------------
namespace detail
{
	template <typename Tuple, std::size_t... Is>
	auto msgpack_unpack_tuple_impl(const uint8_t* data, std::size_t size, std::index_sequence<Is...>)
	{
		return gb::msgpack::unpack<std::tuple_element_t<Is, Tuple>...>(data, size);
	}
} // namespace detail

template <typename Tuple>
auto msgpack_unpack_tuple(const uint8_t* data, std::size_t size)
{
	return detail::msgpack_unpack_tuple_impl<Tuple>(
		data, size, std::make_index_sequence<std::tuple_size_v<Tuple>>{});
}


// ---------------------------------------------------------------------------
// MakeRpcHandler — 统一的RPC处理器工厂
//
// 支持以下类型的可调用对象：
//   — RpcReply 作为第一个参数（可选，触发回复路由）
//   — google::protobuf::Message 派生类（从零拷贝流解析）
//   — 任何 msgpack 可序列化类型（通过 gb::msgpack::unpack 解包）
// ---------------------------------------------------------------------------
template <typename F>
rpc_listen_fun MakeRpcHandler(F f)
{
	using ArgsTuple = typename function_traits<std::decay_t<F>>::args_tuple;

	return [f](const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size) mutable -> void {
		if constexpr (std::tuple_size_v<ArgsTuple> == 0)
		{
			f();
		}
		else
		{
			using P0 = tuple_elem_or_void_t<ArgsTuple, 0>;

			if constexpr (std::is_same_v<P0, RpcReply>)
			{
				if constexpr (std::tuple_size_v<ArgsTuple> == 1)
				{
					// 仅 f(RpcReply)
					f(RpcReply(std::move(meta), session));
				}
				else if constexpr (std::tuple_size_v<ArgsTuple> == 2 && std::is_base_of_v<google::protobuf::Message, tuple_elem_or_void_t<ArgsTuple, 1>>)
				{
					// f(RpcReply, ProtoMsg) — 从流中解析第二个参数
					using P1 = tuple_elem_or_void_t<ArgsTuple, 1>;
					P1 p1;
					if (p1.ParsePartialFromZeroCopyStream(buffer.get()))
						f(RpcReply(std::move(meta), session), std::move(p1));
				}
				else
				{
					// f(RpcReply, T1, T2, ...) — msgpack解包剩余参数
					using TailTuple = tuple_tail_t<1, ArgsTuple>;
					std::string s;
					GetMsgData(meta, buffer, meta_size, data_size, s);
					auto result = msgpack_unpack_tuple<TailTuple>((uint8_t*)s.data(), s.size());
					std::apply(
						[&](auto&&... args) {
							f(RpcReply(std::move(meta), session), std::forward<decltype(args)>(args)...);
						},
						std::move(result));
				}
			}
			else if constexpr (std::tuple_size_v<ArgsTuple> == 1 && std::is_base_of_v<google::protobuf::Message, P0>)
			{
				// f(ProtoMsg) — 单个protobuf参数
				P0 p0;
				if (p0.ParsePartialFromZeroCopyStream(buffer.get()))
					f(std::move(p0));
			}
			else
			{
				// f(T0, T1, ...) — msgpack解包所有参数
				std::string s;
				GetMsgData(meta, buffer, meta_size, data_size, s);
				auto result = msgpack_unpack_tuple<ArgsTuple>((uint8_t*)s.data(), s.size());
				std::apply(
					[&](auto&&... args) {
						f(std::forward<decltype(args)>(args)...);
					},
					std::move(result));
			}
		}
	};
}


// ---------------------------------------------------------------------------
// RpcFunctionaTraits — 仅保留用于 sol::function (Lua) 的特化
// ---------------------------------------------------------------------------
template <class Fn, class F = Fn>
struct RpcFunctionaTraits
{
	static rpc_listen_fun make(F fp)
	{
		static_assert("rpc function invalid");
		return nullptr;
	}
};

template <>
struct RpcFunctionaTraits<sol::function, sol::function>
{
	static rpc_listen_fun make(sol::state* state, sol::function func)
	{
        sol::function main_func = BridgeCallback(std::move(func));
        lua_State*    lstate    = main_func.lua_state();
        return [lstate, func = std::move(main_func)](const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size) -> void {
            int         top = lua_gettop(lstate);
            std::string s   = "";
            GetMsgData(meta, buffer, meta_size, data_size, s);
            RpcReply reply(std::move(meta), session);
            sol::state_view lua_view(lstate);
            if (data_size > 0)
            {
                sol::variadic_args               arg = gb::msgpack::unpack(lua_view, (uint8_t*)s.data(), s.size());
				sol::protected_function_result result = func(reply, arg);
				if (!result.valid())
				{
					OnScriptError(result);
				}
			}
			else
			{
				sol::protected_function_result result = func(reply);
				if (!result.valid())
				{
					OnScriptError(result);
				}
			}
			lua_settop(lstate, top);
		};
	}
};


// ---------------------------------------------------------------------------
// RpcLambdaFunc — 向后兼容的辅助函数，委托给 MakeRpcHandler
// ---------------------------------------------------------------------------
template <typename T, typename F>
rpc_listen_fun RpcLambdaFunc(T lambda, F)
{
	return MakeRpcHandler(std::move(lambda));
}

} // namespace gb

namespace gb
{

// 每个 IO 线程维护自己的 TimerPool，timer 与 io_context 绑定
// Acquire/Release 必须在同一个 IO 线程上调用
class RpcTimerPool : public std::enable_shared_from_this<RpcTimerPool>
{
public:
    RpcTimerPool() = default;
    ~RpcTimerPool() = default;

    struct TimerHandle : public std::enable_shared_from_this<TimerHandle>
    {
        IoService* ios{nullptr};
        mutable Asio::steady_timer timer;
        size_t id{0};

        explicit TimerHandle(IoService& ioservice, size_t i)
            : ios(&ioservice), timer(ioservice), id(i)
        {
        }
    };

    using TimerHandlePtr = std::shared_ptr<TimerHandle>;

    // 从池中获取 timer（必须在正确的 IO 线程上调用）
    TimerHandlePtr Acquire(IoService& ios);

    // 归还 timer 到池中
    void Release(TimerHandlePtr handle);

    // 预热池
    void PreWarm(IoService& ios, size_t count);

    size_t GetPoolSize() const { return pool_size_.load(std::memory_order_relaxed); }
    size_t GetInUseCount() const { return in_use_.load(std::memory_order_relaxed); }

private:
    std::vector<TimerHandlePtr> available_;
    std::atomic<size_t>        pool_size_{0};
    std::atomic<size_t>        in_use_{0};
    size_t                     next_id_{0};
};

using RpcTimerPoolPtr = std::shared_ptr<RpcTimerPool>;

// 获取当前 IO 线程的 thread_local timer pool
RpcTimerPoolPtr& GetCurrentThreadTimerPool();

} // namespace gb

namespace gb
{
constexpr int64_t kRpcdefaultTimeout = 1000 * 5; // 5秒

// ============================================================================
// RpcErrorCode — 所有 RPC 调用结果状态码
// ============================================================================
enum class RpcErrorCode {
    None = 0,
    Timeout = 1,
    Cancel = 2,
    InvalidRequest = 3,
};

// ============================================================================
// RpcResult<T> — 统一 RPC 返回值，类似 NatsResult
// ============================================================================
template <typename T>
struct RpcResult {
    RpcErrorCode error_code{RpcErrorCode::None};
    T value{};
    explicit operator bool() const { return error_code == RpcErrorCode::None; }
};

template <>
struct RpcResult<void> {
    RpcErrorCode error_code{RpcErrorCode::None};
    explicit operator bool() const { return error_code == RpcErrorCode::None; }
};

// 内部生命周期状态
enum class RpcState : uint8_t {
    Pending = 0,
    Completed,
    Timeout,
    Cancelled,
    InvalidRequest,
};

union SequenceId
{
    struct
    {
        uint64_t index : 32;
        uint64_t seq : 32;
    };
    uint64_t value;
};

// 统一 RPC 结果回调 — 代替分散的 done/timeout/cancel 三个回调
using rpc_result_callback = std::function<void(RpcErrorCode, const SessionPtr&, const ReadBufferPtr&, Meta&, int, int64_t)>;


class RpcCall : public std::enable_shared_from_this<RpcCall>
{
public:
    RpcCall();
    ~RpcCall();
    void                      SetId(uint64_t id) { id_ = id; }
    uint64_t                  GetId() { return id_; }
    void                      SetTimeout(int64_t timeout);
    void                      SetSession(const std::shared_ptr<Session>& session);
    void                      BindCurrentExecutor();
    std::shared_ptr<Session>& GetSession() { return session_; }
    void                      Call(Meta& meta,const ReadBufferPtr buffer = nullptr);
    void                      Cancel();
    void                      SetWorkerInfo(uint32_t worker_index, uint32_t local_seq) { worker_index_ = worker_index; local_seq_ = local_seq; }
    bool                      HasSession();
    void                      Done(const SessionPtr& session, const ReadBufferPtr& buffer, Meta& meta, int meta_size, int64_t data_size);
    bool                      IsError();
    RpcErrorCode              ErrorCode();
    template <class F>
    void SetCallBack(F f);

private:
    void StartTimer();
    void StopTimer();

private:
    uint64_t                  id_;
    uint32_t                  worker_index_{0};
    uint32_t                  local_seq_{0};
    RpcTimerPool::TimerHandlePtr timer_handle_;
    std::chrono::steady_clock::duration timeout_;
    std::atomic<RpcState>     state_;
    /// 本次调用的发起时刻（Call 中记录，用于完成时观测耗时直方图）。
    std::chrono::steady_clock::time_point start_time_{};
    std::shared_ptr<Session>  session_;
    rpc_result_callback       result_callback_;
    /// 发起调用时的 trace_id：响应/超时/取消回调还原上下文用。
    std::string               trace_id_;
};

template <class F>
inline void RpcCall::SetCallBack(F f)
{
    using DecayF = std::decay_t<F>;

    if constexpr (std::is_same_v<DecayF, sol::function>)
    {
        sol::function main_func = BridgeCallback(std::move(f));
        lua_State*    lstate    = main_func.lua_state();
        result_callback_ = [lstate, func = std::move(main_func)](
            RpcErrorCode err,
            const SessionPtr& session,
            const ReadBufferPtr& buffer,
            Meta& meta,
            int meta_size,
            int64_t data_size) mutable
        {
            int top = lua_gettop(lstate);
            std::string s = "";
            GetMsgData(meta, buffer, meta_size, data_size, s);
            RpcReply reply(std::move(meta), session);
            sol::state_view lua_view(lstate);

            sol::protected_function_result result;
            if (err == RpcErrorCode::None && data_size > 0)
            {
                sol::variadic_args arg = gb::msgpack::unpack(
                    lua_view, reinterpret_cast<const uint8_t*>(s.data()), s.size());
                result = func(reply, static_cast<int>(err), arg);
            }
            else
            {
                result = func(reply, static_cast<int>(err));
            }
            if (!result.valid())
                OnScriptError(result);
            lua_settop(lstate, top);
        };
    }
    else
    {
        // ── C++ 路径：handler(RpcErrorCode, value_types...) ──
        using Tuple = typename function_traits<DecayF>::args_tuple;
        static_assert(std::tuple_size_v<Tuple> >= 1 &&
                      std::is_same_v<std::decay_t<std::tuple_element_t<0, Tuple>>, RpcErrorCode>,
                      "First parameter of RpcCall::SetCallBack callback must be RpcErrorCode");
        using ValueTypes = tuple_tail_t<1, Tuple>;

        result_callback_ = [f = std::move(f)](
            RpcErrorCode err,
            const SessionPtr& session,
            const ReadBufferPtr& buffer,
            Meta& meta,
            int meta_size,
            int64_t data_size) mutable
        {
            if constexpr (std::tuple_size_v<ValueTypes> == 0)
            {
                f(err);
            }
            else
            {
                if (err == RpcErrorCode::None)
                {
                    std::string s;
                    GetMsgData(meta, buffer, meta_size, data_size, s);
                    auto values = msgpack_unpack_tuple<ValueTypes>(
                        reinterpret_cast<const uint8_t*>(s.data()), s.size());
                    std::apply([&](auto&&... args) {
                        f(RpcErrorCode::None, std::forward<decltype(args)>(args)...);
                    }, std::move(values));
                }
                else
                {
                    std::apply([err, &f](auto&&... args) {
                        f(err, std::forward<decltype(args)>(args)...);
                    }, ValueTypes{});
                }
            }
        };
    }
}


using RpcCallPtr = std::shared_ptr<RpcCall>;
} // namespace gb

namespace gb {

// ============================================================================
// Thread-Local RPC 注册表和调用栈
// ============================================================================

class ThreadLocalRpcContext {
public:
    // 获取当前线程的上下文
    static ThreadLocalRpcContext& Current();

    // ========== 注册阶段（仅初始化时调用） ==========
    
    /// 在当前线程注册 RPC 处理器
    /// 应该在服务器启动期、同一线程内调用
    void RegisterRpcFunction(uint64_t method_hash, rpc_listen_fun fn);

    /// 冻结此线程的 RPC 注册表，之后只能读不能写
    void FreezeRpc();

    // ========== 运行期查询（零锁） ==========

    /// 查找已注册的 RPC 处理器，返回 nullptr 表示未找到
    const rpc_listen_fun* FindRpcFunction(uint64_t method_hash) const;

    // ========== RPC 调用追踪（零锁） ==========

    /// 记录待处理的 RPC 调用（在 RPC 发起时调用）
    /// 返回 true 表示插入成功，false 表示已存在（错误）
    bool InsertRpcCall(uint64_t seq_id, const RpcCallPtr& call);

    /// 删除已完成的 RPC 调用
    /// 返回对应的 RpcCallPtr，如果不存在返回 nullptr
    RpcCallPtr RemoveRpcCall(uint64_t seq_id);

    /// 查找待处理的 RPC 调用（不删除）
    RpcCallPtr FindRpcCall(uint64_t seq_id) const;

    /// 获取所有待处理的 RPC 调用（用于清理/超时检测）
    std::vector<RpcCallPtr> GetAllRpcCalls() const;

    /// 清空所有待处理 RPC 调用
    void ClearAllRpcCalls();

private:
    ThreadLocalRpcContext() = default;
    ~ThreadLocalRpcContext() = default;

    // 禁止拷贝和移动
    ThreadLocalRpcContext(const ThreadLocalRpcContext&) = delete;
    ThreadLocalRpcContext& operator=(const ThreadLocalRpcContext&) = delete;
    ThreadLocalRpcContext(ThreadLocalRpcContext&&) = delete;
    ThreadLocalRpcContext& operator=(ThreadLocalRpcContext&&) = delete;

private:
    // RPC 方法哈希值 -> 处理函数
    // 初始化完后不再修改，只读访问（无锁）
    std::unordered_map<uint64_t, rpc_listen_fun> rpc_interface_map_;

    // RPC sequence id -> RpcCall (正在等待的调用)
    // 仅本线程访问，无需锁
    std::unordered_map<uint64_t, RpcCallPtr> rpc_caller_map_;

    bool frozen_{false};
};

// ============================================================================
// 全局维护：用于初始化时收集所有线程的 RPC 注册
// ============================================================================

/// 注册所有线程的 RPC（在所有 Worker 启动后调用）
/// 这个函数遍历所有 Worker，在各自线程内注册 RPC
void InitializeAllThreadLocalRpc();

/// 冻结所有线程的 RPC 注册表（启动完成后调用）
void FreezeAllThreadLocalRpc();

} // namespace gb

namespace gb {class NetworkManager : public Singleton<NetworkManager>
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
		uint64_t method_key = gb::md5::MD5Hash64(method.c_str());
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

}

namespace gb {namespace detail
{

template <typename T>
class RpcAwaitState
{
public:
    void Bind(std::coroutine_handle<> handle, WorkerExecutor exec)
    {
        handle_   = handle;
        executor_ = std::move(exec);
    }

    void Complete(T value)
    {
        result_.emplace(std::move(value));
        NotifyCompleted();
    }

    bool FinishSuspend()
    {
        suspend_finished_.store(true, std::memory_order_release);
        return completed_.load(std::memory_order_acquire);
    }

    T TakeResult()
    {
        if (result_)
            return std::move(*result_);
        return {};
    }

private:
    void NotifyCompleted()
    {
        if (completed_.exchange(true, std::memory_order_acq_rel))
            return;
        if (suspend_finished_.load(std::memory_order_acquire))
        {
            auto h = handle_;
            executor_.schedule([h]() { h.resume(); });
        }
    }

private:
    std::optional<T>        result_{};
    std::coroutine_handle<> handle_{};
    WorkerExecutor                executor_;
    std::atomic<bool>       suspend_finished_{false};
    std::atomic<bool>       completed_{false};
};

template <typename Tuple>
void InvokeRpcCall(const RpcCallPtr& call, const std::string& method, uint64_t id, Tuple&& args)
{
    std::apply(
        [&](auto&&... values) {
            gb::NetworkManager::Instance()->Call(call, method, id, std::forward<decltype(values)>(values)...);
        },
        std::forward<Tuple>(args));
}

} // namespace detail

template <typename T>
struct RpcCallAwaiter
{
public:
    using state_type  = detail::RpcAwaitState<T>;
    using binder_type = std::function<void(const std::shared_ptr<state_type>&)>;

public:
    explicit RpcCallAwaiter(binder_type binder) :
        state_(std::make_shared<state_type>()), binder_(std::move(binder))
    {
    }

public:
    bool await_ready() noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> handle)
    {
        state_->Bind(handle, WorkerExecutor::Current(true));
        binder_(state_);
        return !state_->FinishSuspend();
    }

    T await_resume() { return state_->TakeResult(); }

private:
    std::shared_ptr<state_type> state_;
    binder_type                 binder_;
};

template <typename T1 = void, typename... Rets>
struct CoRpc
{
    using ResultType = std::conditional_t<sizeof...(Rets) == 0, T1, std::tuple<T1, Rets...>>;
    using ReturnType = RpcResult<ResultType>;

    template <typename... Args>
    static async_simple::coro::Lazy<ReturnType> execute(RpcCallPtr call, std::string method, uint64_t id, Args... args) noexcept
    {
        auto args_tuple = std::make_tuple(std::forward<Args>(args)...);
        if constexpr (sizeof...(Rets) == 0)
        {
            if constexpr (std::is_void_v<T1>)
            {
                co_return co_await RpcCallAwaiter<ReturnType>{[call = std::move(call), method = std::move(method), id, args_tuple = std::move(args_tuple)](const std::shared_ptr<detail::RpcAwaitState<ReturnType>>& state) mutable {
                    call->SetCallBack([state](RpcErrorCode err) {
                        state->Complete(ReturnType{err});
                    });
                    detail::InvokeRpcCall(call, method, id, std::move(args_tuple));
                }};
            }
            else
            {
                co_return co_await RpcCallAwaiter<ReturnType>{[call = std::move(call), method = std::move(method), id, args_tuple = std::move(args_tuple)](const std::shared_ptr<detail::RpcAwaitState<ReturnType>>& state) mutable {
                    call->SetCallBack([state](RpcErrorCode err, T1 value) {
                        state->Complete(ReturnType{err, std::move(value)});
                    });
                    detail::InvokeRpcCall(call, method, id, std::move(args_tuple));
                }};
            }
        }
        else
        {
            co_return co_await RpcCallAwaiter<ReturnType>{[call = std::move(call), method = std::move(method), id, args_tuple = std::move(args_tuple)](const std::shared_ptr<detail::RpcAwaitState<ReturnType>>& state) mutable {
                call->SetCallBack([state](RpcErrorCode err, T1 value, Rets... rest) {
                    state->Complete(ReturnType{err, std::make_tuple(std::move(value), std::move(rest)...)});
                });
                detail::InvokeRpcCall(call, method, id, std::move(args_tuple));
            }};
        }
    }
};

}
} // export
