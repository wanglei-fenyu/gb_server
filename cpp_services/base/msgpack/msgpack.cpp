module;
#include <sol/sol.hpp>
#include <math.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <list>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <lua.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.msgpack;

namespace gb::msgpack {std::vector<uint8_t> pack(sol::variadic_args& args)
{
	auto packer = Packer{};
	for (int i = 0; i < args.size(); ++i)
	{
		packer(args[i]);
	}

	return std::move(packer.move());
}

std::vector<uint8_t> pack(sol::variadic_args&& args)
{
	auto packer = Packer{};
	for (int i = 0; i < args.size(); ++i)
	{
		packer(args[i]);
	}
	return std::move(packer.move());
}

std::vector<uint8_t> pack(sol::protected_function_result& args)
{
	auto packer = Packer{};
	for (int i = 0; i < args.return_count(); ++i)
	{
		packer(args[i]);
	}
	return std::move(packer.move());
}

std::vector<uint8_t> pack(sol::protected_function_result&& args)
{
	auto packer = Packer{};
	for (int i = 0; i < args.return_count(); ++i)
	{
		packer(args[i]);
	}
	return std::move(packer.move());
}





namespace
{
// 把 data 中每个完整的顶层值压入 Lua 栈，返回只覆盖本次压栈值的 variadic_args。
// 解包失败时 Unpacker 已回滚失败值自身的部分压栈，这里按实际栈增量统计；
// 调用方原有的栈内容（base 以下）不会被算作结果。
sol::variadic_args unpack_stack(sol::state_view& state, const uint8_t* dataStart, const std::size_t size, std::error_code& ec)
{
	auto unpacker = Unpacker(dataStart, size);
	lua_State* L = state.lua_state();
	const int base = lua_gettop(L);
	while (!unpacker.empty())
	{
		if (!lua_checkstack(L, 8))
		{
			unpacker.ec = make_error_code(UnPackErrorType::eOutRange);
			break;
		}
		unpacker(state);
		if (unpacker.ec)
			break;
	}
	ec = unpacker.ec;
	const int count = lua_gettop(L) - base;
	// 返回值会把已压栈的 count 个结果再复制成返回值，需再确保 count 个槽位
	lua_checkstack(L, count + 8);
	return sol::variadic_args(L, base + 1, base + count);
}
} // namespace

sol::variadic_args unpack(sol::state_view& state, const uint8_t* dataStart, const std::size_t size, std::error_code& ec)
{
	return unpack_stack(state, dataStart, size, ec);
}

sol::variadic_args unpack(sol::state_view& state, const uint8_t* dataStart, const std::size_t size)
{
	std::error_code ec;
	return unpack_stack(state, dataStart, size, ec);
}

sol::variadic_args unpack(sol::state_view& state, const std::vector<uint8_t>& data, std::error_code& ec)
{
	return unpack_stack(state, data.data(), data.size(), ec);
}

sol::variadic_args unpack(sol::state_view& state, const std::vector<uint8_t>& data)
{
	std::error_code ec;
	return unpack_stack(state, data.data(), data.size(), ec);
}

}
