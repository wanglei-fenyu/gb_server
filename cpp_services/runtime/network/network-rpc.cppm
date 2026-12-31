// ============================================================================
// gb.runtime.network : rpc — RpcReply、Lua 桥、Net/Rpc 处理器工厂、RpcTimerPool、RpcCall 与 ThreadLocalRpcContext
// ============================================================================
module;
#include <cstddef>
#include <source_location>
#include <string_view>
#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <type_traits>
#include <utility>
#include <memory>
#include <functional>
#include <vector>
#include <atomic>
#include <chrono>
#include <string>
#include <climits>
#include <unordered_map>

export module gb.runtime.network : rpc;
import gb.base.buffer;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.misc;
import gb.base.metrics;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
import gb.base.proto_fwd;
import :util;
export {
namespace gb
{

namespace detail
{
    /// 解码失败统一入口：记录丢弃指标与原因，绝不把默认构造/半截数据交给业务 handler。
    inline void RejectDecode(const Meta& meta, const char* where, const char* what)
    {
        gb::metrics::Metrics::Instance().Messages().OnDropped("decode_failed");
        gb::log::Warn(std::source_location::current(), "{}: {} decode failed, message rejected (type={} uid={} compress={})",
                      where, what, meta.type, meta.user_unique_id, static_cast<int>(meta.compress_type));
    }

    /// 解析 protobuf 消息体：
    ///   - 未压缩：直接从当前读游标零拷贝解析（保持原有热路径）；
    ///   - 压缩：先按帧声明长度完整解压并校验完整性/上限/尾随数据，再解析；任何错误返回 false。
    template <typename Msg>
    bool ParseProtoPayload(Msg& msg, const ReadBufferPtr& buffer, const Meta& meta, int64_t data_size)
    {
        if (meta.compress_type == CompressType::CompressTypeNone)
            return msg.ParsePartialFromZeroCopyStream(buffer.get());
        if (!IsSupportedCompressType(static_cast<int8_t>(meta.compress_type)))
            return false;
        std::string raw;
        if (!ReadPayloadBytes(buffer, data_size, raw))
            return false;
        std::string decoded;
        if (DecodeCompressedPayload(static_cast<CompressType>(meta.compress_type), raw.data(), raw.size(),
                                    kMaxDecompressedBytes, decoded) != CompressionError::None)
            return false;
        if (decoded.size() > static_cast<size_t>(INT_MAX))
            return false;
        return msg.ParsePartialFromArray(decoded.data(), static_cast<int>(decoded.size()));
    }
} // namespace detail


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
                if (detail::ParseProtoPayload(p0, buffer, meta, data_size))
                    fn(p0);
                else
                    detail::RejectDecode(meta, "NetHandler", "protobuf");
            }
        }
        else if constexpr (N == 2)
        {
            using P0 = tuple_elem_or_void_t<ArgsTuple, 0>;
            using P1 = tuple_elem_or_void_t<ArgsTuple, 1>;
            if constexpr (std::is_same_v<P0, std::shared_ptr<Session>> && std::is_base_of_v<google::protobuf::Message, P1>)
            {
                P1 p1;
                if (detail::ParseProtoPayload(p1, buffer, meta, data_size))
                    fn(session, std::move(p1));
                else
                    detail::RejectDecode(meta, "NetHandler", "protobuf");
            }
            else if constexpr (std::is_base_of_v<google::protobuf::Message, P0> && std::is_base_of_v<google::protobuf::Message, P1>)
            {
                P0 p0;
                if (detail::ParseProtoPayload(p0, buffer, meta, data_size))
                    fn(meta, std::move(p0));
                else
                    detail::RejectDecode(meta, "NetHandler", "protobuf");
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
                if (detail::ParseProtoPayload(p2, buffer, meta, data_size))
                    fn(meta, session, std::move(p2));
                else
                    detail::RejectDecode(meta, "NetHandler", "protobuf");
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
	auto msgpack_unpack_tuple_impl(const uint8_t* data, std::size_t size, std::error_code& ec, std::index_sequence<Is...>)
	{
		return gb::msgpack::unpack<std::tuple_element_t<Is, Tuple>...>(data, size, ec);
	}
} // namespace detail

template <typename Tuple>
auto msgpack_unpack_tuple(const uint8_t* data, std::size_t size, std::error_code& ec)
{
	return detail::msgpack_unpack_tuple_impl<Tuple>(
		data, size, ec, std::make_index_sequence<std::tuple_size_v<Tuple>>{});
}

// 跳过前 Offset 个元素（例如 RpcReply），只解包剩余参数；用显式 tuple_element 展开，
// 不依赖 tuple_tail_t 别名在 MSVC 模块接口中的两阶段求值行为。
namespace detail
{
	template <typename Tuple, std::size_t Offset, std::size_t... Is>
	auto msgpack_unpack_tail_impl(const uint8_t* data, std::size_t size, std::error_code& ec, std::index_sequence<Is...>)
	{
		return gb::msgpack::unpack<std::tuple_element_t<Offset + Is, Tuple>...>(data, size, ec);
	}
} // namespace detail

template <typename Tuple, std::size_t Offset>
auto msgpack_unpack_tail(const uint8_t* data, std::size_t size, std::error_code& ec)
{
	return detail::msgpack_unpack_tail_impl<Tuple, Offset>(
		data, size, ec, std::make_index_sequence<std::tuple_size_v<Tuple> - Offset>{});
}


// ---------------------------------------------------------------------------
// MakeRpcHandler — 统一的RPC处理器工厂
//
// 支持以下类型的可调用对象：
//   — RpcReply 作为第一个参数（可选，触发回复路由）
//   — google::protobuf::Message 派生类（从零拷贝流解析）
//   — 任何 msgpack 可序列化类型（通过 gb::msgpack::unpack 解包）
// ---------------------------------------------------------------------------
namespace detail
{
// 独立函数模板承载 if constexpr 分派：MSVC 在模块接口的泛型 lambda 内会错误实例化
// 未选中的 else 分支（曾导致 f(RpcReply, T) 处理器的 msgpack 元组解包编译失败）。
template <typename ArgsTuple, typename F>
void InvokeRpcHandler(F& f, const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size)
{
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
				if (detail::ParseProtoPayload(p1, buffer, meta, data_size))
					f(RpcReply(std::move(meta), session), std::move(p1));
				else
					detail::RejectDecode(meta, "RpcHandler", "protobuf");
			}
			else
			{
				// f(RpcReply, T1, T2, ...) — msgpack解包剩余参数
				std::string s;
				if (!GetMsgData(meta, buffer, meta_size, data_size, s))
				{
					detail::RejectDecode(meta, "RpcHandler", "msgpack payload");
					return;
				}
				std::error_code ec;
				auto result = msgpack_unpack_tail<ArgsTuple, 1>(reinterpret_cast<const uint8_t*>(s.data()), s.size(), ec);
				if (ec)
				{
					detail::RejectDecode(meta, "RpcHandler", "msgpack arguments");
					return;
				}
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
			if (detail::ParseProtoPayload(p0, buffer, meta, data_size))
				f(std::move(p0));
			else
				detail::RejectDecode(meta, "RpcHandler", "protobuf");
		}
		else
		{
			// f(T0, T1, ...) — msgpack解包所有参数
			std::string s;
			if (!GetMsgData(meta, buffer, meta_size, data_size, s))
			{
				detail::RejectDecode(meta, "RpcHandler", "msgpack payload");
				return;
			}
			std::error_code ec;
			auto result = msgpack_unpack_tuple<ArgsTuple>(reinterpret_cast<const uint8_t*>(s.data()), s.size(), ec);
			if (ec)
			{
				detail::RejectDecode(meta, "RpcHandler", "msgpack arguments");
				return;
			}
			std::apply(
				[&](auto&&... args) {
					f(std::forward<decltype(args)>(args)...);
				},
				std::move(result));
		}
	}

}
} // namespace detail

template <typename F>
rpc_listen_fun MakeRpcHandler(F f)
{
	using ArgsTuple = typename function_traits<std::decay_t<F>>::args_tuple;

	return [f](const SessionPtr& session, const ReadBufferPtr& buffer, gb::Meta& meta, int meta_size, int64_t data_size) mutable -> void {
		detail::InvokeRpcHandler<ArgsTuple>(f, session, buffer, meta, meta_size, data_size);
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
            if (!GetMsgData(meta, buffer, meta_size, data_size, s))
            {
                detail::RejectDecode(meta, "LuaRpcHandler", "payload");
                return;
            }
            RpcReply reply(std::move(meta), session);
            sol::state_view lua_view(lstate);
            if (data_size > 0)
            {
                std::error_code ec;
                sol::variadic_args               arg = gb::msgpack::unpack(lua_view, (uint8_t*)s.data(), s.size(), ec);
                if (ec)
                {
                    gb::log::Warn(std::source_location::current(), "LuaRpcHandler: msgpack unpack failed, message rejected");
                    lua_settop(lstate, top);
                    return;
                }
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
            const bool payload_ok = GetMsgData(meta, buffer, meta_size, data_size, s);
            RpcReply reply(std::move(meta), session);
            sol::state_view lua_view(lstate);

            sol::protected_function_result result;
            if (err == RpcErrorCode::None && data_size > 0 && payload_ok)
            {
                std::error_code ec;
                sol::variadic_args arg = gb::msgpack::unpack(
                    lua_view, reinterpret_cast<const uint8_t*>(s.data()), s.size(), ec);
                if (ec)
                {
                    // 响应体解包失败：把错误码交给回调，不把默认构造/半截参数当成功结果。
                    gb::log::Warn(std::source_location::current(), "RpcCall callback: response msgpack unpack failed");
                    result = func(reply, static_cast<int>(RpcErrorCode::InvalidRequest));
                }
                else
                {
                    result = func(reply, static_cast<int>(err), arg);
                }
            }
            else if (err == RpcErrorCode::None && data_size > 0 && !payload_ok)
            {
                result = func(reply, static_cast<int>(RpcErrorCode::InvalidRequest));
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
                    std::error_code ec;
                    if (!GetMsgData(meta, buffer, meta_size, data_size, s))
                    {
                        gb::log::Warn(std::source_location::current(), "RpcCall callback: response payload decode failed");
                        std::apply([&f](auto&&... args) {
                            f(RpcErrorCode::InvalidRequest, std::forward<decltype(args)>(args)...);
                        }, ValueTypes{});
                        return;
                    }
                    auto values = msgpack_unpack_tuple<ValueTypes>(
                        reinterpret_cast<const uint8_t*>(s.data()), s.size(), ec);
                    if (ec)
                    {
                        gb::log::Warn(std::source_location::current(), "RpcCall callback: response msgpack unpack failed");
                        std::apply([&f](auto&&... args) {
                            f(RpcErrorCode::InvalidRequest, std::forward<decltype(args)>(args)...);
                        }, ValueTypes{});
                        return;
                    }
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
} // export
