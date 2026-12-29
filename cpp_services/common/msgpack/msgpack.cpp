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





sol::variadic_args unpack(sol::state_view& state, const uint8_t* dataStart, const std::size_t size, std::error_code& ec)
{
	auto unpacker = Unpacker(dataStart, size);
	int i = 0;
	while (!unpacker.empty())
	{
		lua_checkstack(state.lua_state(), 8);
		unpacker(state);
		i++;
		if (unpacker.ec)
			break;
	}
	ec = unpacker.ec;
	// 返回值会把已压栈的 i 个结果再复制成返回值，需再确保 i 个槽位
	lua_checkstack(state.lua_state(), i + 8);
	sol::variadic_args ret(state.lua_state(), lua_gettop(state.lua_state()) - i + 1, lua_gettop(state.lua_state()));
	return ret;
}

sol::variadic_args unpack(sol::state_view& state, const uint8_t* dataStart, const std::size_t size)
{
	auto unpacker = Unpacker(dataStart, size);
	int i = 0;
	while (!unpacker.empty())
	{
		lua_checkstack(state.lua_state(), 8);
		unpacker(state);
		i++;
		if (unpacker.ec)
			break;
	}
	// 返回值会把已压栈的 i 个结果再复制成返回值，需再确保 i 个槽位
	lua_checkstack(state.lua_state(), i + 8);
	sol::variadic_args ret(state.lua_state(), lua_gettop(state.lua_state()) - i + 1, lua_gettop(state.lua_state()));
	return ret;
}

sol::variadic_args unpack(sol::state_view& state, const std::vector<uint8_t>& data, std::error_code& ec)
{
	auto unpacker = Unpacker(data.data(), data.size());
	int i = 0;
	while (!unpacker.empty())
	{
		lua_checkstack(state.lua_state(), 8);
		unpacker(state);
		i++;
		if (unpacker.ec)
			break;
	}
	ec = unpacker.ec;
	// 返回值会把已压栈的 i 个结果再复制成返回值，需再确保 i 个槽位
	lua_checkstack(state.lua_state(), i + 8);
	sol::variadic_args ret(state.lua_state(), lua_gettop(state.lua_state()) - i + 1, lua_gettop(state.lua_state()));
	return ret;

}

sol::variadic_args unpack(sol::state_view& state, const std::vector<uint8_t>& data)
{
	auto unpacker = Unpacker(data.data(), data.size());
	int i = 0;
	while (!unpacker.empty())
	{
		lua_checkstack(state.lua_state(), 8);
		unpacker(state);
		i++;
		if (unpacker.ec)
			break;
	}
	// 返回值会把已压栈的 i 个结果再复制成返回值，需再确保 i 个槽位
	lua_checkstack(state.lua_state(), i + 8);
	sol::variadic_args ret(state.lua_state(), lua_gettop(state.lua_state()) - i + 1, lua_gettop(state.lua_state()));
	return ret;
}

}
