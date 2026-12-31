// ============================================================================
// gb.runtime.network : util — GetMsgData、function_traits 与元组辅助
// ============================================================================
module;
#include <cstddef>
#include <source_location>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <string>

export module gb.runtime.network : util;
import gb.base.buffer;
import gb.base.define;
import gb.base.handoff;
import gb.base.log;
import gb.base.misc;
import gb.base.msgpack;
import gb.net.base;
import gb.net.io;
import gb.runtime.router;
import gb.runtime.worker;
import gb.script.core;
import gb.base.proto_fwd;
export {
namespace gb
{
	/// 从消息帧中解出 RPC 载荷（msgpack 字节）：非压缩时直接拷贝 data_size 字节；
	/// 压缩时先完整解压校验（拒绝截断/损坏/超限/尾随垃圾），再解出 varint32 长度前缀后的数据。
	/// 返回 false 时必须拒绝本次请求，调用方不得使用 out_s（其中不保留半截内容）。
	bool GetMsgData(Meta& meta, ReadBufferPtr buffer, int meta_size, int64_t data_size, std::string& out_s);

	/// 从当前读游标精确读取 data_size 字节；不足则失败并清空输出。
	bool ReadPayloadBytes(ReadBufferPtr buffer, int64_t data_size, std::string& out_s);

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
} // export
