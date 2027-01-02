// ============================================================================
// gb.base.msgpack : unpacker — Unpacker 解包器与 unpack 重载
// ============================================================================
module;
#include <algorithm>
#include <sol/sol.hpp>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

export module gb.base.msgpack : unpacker;
import :types;
import :traits;
export {
namespace gb::msgpack
{
// ---------- Unpacker（解包器） ----------
class Unpacker
{
public:
    Unpacker() : dataPointer_(nullptr), dataEnd_(nullptr) {}
    Unpacker(const uint8_t *dataStart, std::size_t size) : dataPointer_(dataStart), dataEnd_(dataStart + size) {}

    std::error_code ec{};

public:
    template <typename... Types>
    void operator()(Types &...args)
    {
        (unpack_type(std::forward<Types &>(args)), ...);
    }

    template <typename... Types>
    void process(Types &...args)
    {
        (unpack_type(std::forward<Types &>(args)), ...);
    }

    void set_data(const uint8_t *start, std::size_t size)
    {
        dataPointer_ = start;
        dataEnd_ = start + size;
    }

    bool empty()
    {
        return dataEnd_ - dataPointer_ <= 0;
    }

private:
    uint8_t safe_data()
    {
        if (dataPointer_ < dataEnd_)
            return *dataPointer_;
        ec = make_error_code(UnPackErrorType::eOutRange);
        return 0;
    }

    void safe_incremen(std::size_t size = 1)
    {
        if (dataPointer_ + size <= dataEnd_)
            dataPointer_ += size;
        else
        {
            dataPointer_ = dataEnd_;
            ec = make_error_code(UnPackErrorType::eOutRange);
        }
    }

    // ------------------------------------------------------------
    //  优化整数读取：不用位集，直接字节拼装
    // ------------------------------------------------------------
    template <typename Int>
    void read_be_unsigned(Int &out)
    {
        static_assert(std::is_unsigned_v<Int>);
        out = 0;
        for (size_t i = 0; i < sizeof(Int); ++i)
        {
            out = (out << 8) | safe_data();
            safe_incremen();
        }
    }

    template <typename Int>
    void read_be_signed(Int &out)
    {
        using Unsigned = typename std::make_unsigned<Int>::type;
        Unsigned u = 0;
        for (size_t i = 0; i < sizeof(Int); ++i)
        {
            u = (u << 8) | safe_data();
            safe_incremen();
        }
        // 二进制补码转换
        constexpr Unsigned sign_mask = Unsigned(1) << (sizeof(Int) * 8 - 1);
        if (u & sign_mask)
            out = -static_cast<Int>(~u + 1);
        else
            out = static_cast<Int>(u);
    }

    template <class T>
    void unpack_type(T &value)
    {
        if constexpr (std::is_enum<typename std::decay<T>::type>::value)
        {
            int32_t v = 0;
            unpack_type(v);
            value = (T)v;
        }
        else if constexpr (is_map<typename std::decay<T>::type>::value)
        {
            unpack_map(value);
        }
        else if constexpr (is_containe<typename std::decay<T>::type>::value)
        {
            unpack_array(value);
        }
        else if constexpr (is_stdarray<typename std::decay<T>::type>::value)
        {
            unpack_stdarray(value);
        }
        else if constexpr (is_stack_proxy<typename std::decay<T>::type>::value)
        {
            unpack_stack_proxy(value);
        }
        else if constexpr (std::is_arithmetic_v<typename std::decay<T>::type>)
        {
            unpack_number(value);
        }
        else
        {
            if constexpr (has_pack<typename std::decay<T>::type>::value)
            {
                value.unpack(*this);
            }
        }
    }

    template <class Clock, class Duration>
    void unpack_type(std::chrono::time_point<Clock, Duration> &value)
    {
        using RepType = typename std::chrono::time_point<Clock, Duration>::rep;
        using DurationType = Duration;
        using TimepointType = typename std::chrono::time_point<Clock, Duration>;
        auto placeholder = RepType{};
        unpack_type(placeholder);
        value = TimepointType(DurationType(placeholder));
    }

    template <class T>
    void unpack_array(T &array)
    {
        using ValueType = typename T::value_type;
        uint8_t byte = safe_data();

        if (byte >= 0x90 && byte <= 0x9f)
        {
            std::size_t array_size = byte & 0x0f;
            safe_incremen();
            if constexpr (requires { array.reserve(std::size_t{}); })
                if (array_size)
                    array.reserve(array_size);
            for (std::size_t i = 0; i < array_size; ++i)
            {
                ValueType val{};
                unpack_type(val);
                if (ec)
                    return;
                array.emplace_back(val);
            }
        }
        else if (byte == (uint8_t)format_t::array32)
        {
            safe_incremen();
            uint32_t array_size = 0;
            read_be_unsigned(array_size);
            if (ec)
                return;
            if constexpr (requires { array.reserve(std::size_t{}); })
                if (array_size)
                    array.reserve(array_size);
            for (std::size_t i = 0; i < array_size; ++i)
            {
                ValueType val{};
                unpack_type(val);
                if (ec)
                    return;
                array.emplace_back(val);
            }
        }
        else if (byte == (uint8_t)format_t::array16)
        {
            safe_incremen();
            uint16_t array_size = 0;
            read_be_unsigned(array_size);
            if (ec)
                return;
            if constexpr (requires { array.reserve(std::size_t{}); })
                if (array_size)
                    array.reserve(array_size);
            for (std::size_t i = 0; i < array_size; ++i)
            {
                ValueType val{};
                unpack_type(val);
                if (ec)
                    return;
                array.emplace_back(val);
            }
        }
        else if (byte == (uint8_t)format_t::table)
        {
            safe_incremen();
            uint32_t table_size = 0;
            read_be_unsigned(table_size);
            if (ec)
                return;
            if constexpr (requires { std::declval<T &>()[std::declval<int64_t>()]; })
            {
                if (table_size > 0)
                    array.resize(table_size);
                for (std::size_t i = 0; i < table_size; ++i)
                {
                    int64_t key{};
                    ValueType val{};
                    unpack_type(key);
                    if (ec)
                        return;
                    unpack_type(val);
                    if (ec)
                        return;
                    array[key - 1] = std::move(val);
                }
            }
        }
        else
        {
            ec = make_error_code(UnPackErrorType::eOutRange);
        }
    }

    template <typename T>
    void unpack_stdarray(T &array)
    {
        using ValueType = typename T::value_type;
        auto vec = std::vector<ValueType>{};
        unpack_array(vec);
        std::copy(vec.begin(), vec.end(), array.begin());
    }

    template <typename T>
    void unpack_map(T &map)
    {
        using KeyType = typename T::key_type;
        using MappedType = typename T::mapped_type;
        uint8_t byte = safe_data();

        if (byte >= 0x80 && byte <= 0x8f)
        {
            std::size_t map_size = byte & 0x0f;
            safe_incremen();
            if constexpr (requires { map.reserve(std::size_t{}); })
                if (map_size)
                    map.reserve(map_size);
            for (std::size_t i = 0; i < map_size; ++i)
            {
                KeyType key{};
                MappedType val{};
                unpack_type(key);
                if (ec)
                    return;
                unpack_type(val);
                if (ec)
                    return;
                map.insert_or_assign(key, val);
            }
        }
        else if (byte == (uint8_t)format_t::map32 || byte == (uint8_t)format_t::table)
        {
            safe_incremen();
            uint32_t map_size = 0;
            read_be_unsigned(map_size);
            if (ec)
                return;
            if constexpr (requires { map.reserve(std::size_t{}); })
                if (map_size)
                    map.reserve(map_size);
            for (std::size_t i = 0; i < map_size; ++i)
            {
                KeyType key{};
                MappedType val{};
                unpack_type(key);
                if (ec)
                    return;
                unpack_type(val);
                if (ec)
                    return;
                map.insert_or_assign(key, val);
            }
        }
        else if (byte == (uint8_t)format_t::map16)
        {
            safe_incremen();
            uint16_t map_size = 0;
            read_be_unsigned(map_size);
            if (ec)
                return;
            if constexpr (requires { map.reserve(std::size_t{}); })
                if (map_size)
                    map.reserve(map_size);
            for (std::size_t i = 0; i < map_size; ++i)
            {
                KeyType key{};
                MappedType val{};
                unpack_type(key);
                if (ec)
                    return;
                unpack_type(val);
                if (ec)
                    return;
                map.insert_or_assign(key, val);
            }
        }
    }

    template <typename T>
    void unpack_stack_proxy(T &state)
    {
        // Lua C API 约定：连续向栈压入超过 LUA_MINSTACK(20) 个值前必须确保栈空间，
        // 否则会写越界踩坏 Lua 栈块（mimalloc 下表现为堆损坏）。
        if (!lua_checkstack(state.lua_state(), 4))
        {
            ec = make_error_code(UnPackErrorType::eOutRange);
            return;
        }
        // 成功时恰好压入一个值；失败时不留下任何值，调用方按 ec 决定是否继续。
        const int stack_top = lua_gettop(state.lua_state());
        uint8_t byte = safe_data();
        if (ec)
            return;
        switch (byte)
        {
        case (uint8_t)format_t::nil:
        {
            lua_pushnil(state.lua_state());
            safe_incremen();
            break;
        }
        case (uint8_t)format_t::false_bool:
        {
            lua_pushboolean(state.lua_state(), false);
            safe_incremen();
            break;
        }
        case (uint8_t)format_t::true_bool:
        {
            lua_pushboolean(state.lua_state(), true);
            safe_incremen();
            break;
        }
        case (uint8_t)format_t::bin8:
        case (uint8_t)format_t::bin16:
        case (uint8_t)format_t::bin32:
        {
            std::vector<uint8_t> value;
            unpack_type(value);
            if (ec)
                break;
            lua_pushlstring(state.lua_state(), (char *)(value.data()), value.size());
            break;
        }
        case (uint8_t)format_t::float32:
        {
            float value = 0.f;
            unpack_type(value);
            if (ec)
                break;
            lua_pushnumber(state.lua_state(), value);
            break;
        }
        case (uint8_t)format_t::float64:
        {
            double value = 0.f;
            unpack_type(value);
            if (ec)
                break;
            lua_pushnumber(state.lua_state(), value);
            break;
        }
        case (uint8_t)format_t::uint8:
        case (uint8_t)format_t::uint16:
        case (uint8_t)format_t::uint32:
        case (uint8_t)format_t::uint64:
        {
            uint64_t value = 0;
            unpack_type(value);
            if (ec)
                break;
            lua_pushinteger(state.lua_state(), value);
            break;
        }
        case (uint8_t)format_t::int8:
        case (uint8_t)format_t::int16:
        case (uint8_t)format_t::int32:
        case (uint8_t)format_t::int64:
        {
            int64_t value = 0;
            unpack_type(value);
            if (ec)
                break;
            lua_pushinteger(state.lua_state(), value);
            break;
        }
        case (uint8_t)format_t::str8:
        case (uint8_t)format_t::str16:
        case (uint8_t)format_t::str32:
        {
            std::string value;
            unpack_type(value);
            if (ec)
                break;
            lua_pushlstring(state.lua_state(), value.c_str(), value.size());
            break;
        }
        case (uint8_t)format_t::array16:
        case (uint8_t)format_t::array32:
        case (uint8_t)format_t::map16:
        case (uint8_t)format_t::map32:
        case (uint8_t)format_t::table:
        {
            unpack_table(state);
            break;
        }
        default:
        {
            if (byte >= 0x00 && byte <= 0x7f)
            {
                // 正数 fixint
                uint8_t value = byte;
                safe_incremen();
                lua_pushinteger(state.lua_state(), value);
            }
            else if (byte >= 0xe0 && byte <= 0xff)
            {
                // 负数 fixint
                int8_t value = static_cast<int8_t>(byte);
                safe_incremen();
                lua_pushinteger(state.lua_state(), value);
            }
            else if (byte >= 0x90 && byte <= 0x9f)
            {
                // fixarray
                unpack_table(state);
            }
            else if (byte >= 0x80 && byte <= 0x8f)
            {
                // fixmap
                unpack_table(state);
            }
            else if (byte >= 0xa0 && byte <= 0xbf)
            {
                // fixstr
                std::size_t strSize = byte & 0b00011111;
                safe_incremen();
                if (strSize <= static_cast<std::size_t>(dataEnd_ - dataPointer_))
                {
                    lua_pushlstring(state.lua_state(), (char *)(dataPointer_), strSize);
                    safe_incremen(strSize);
                }
                else
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                }
            }
            else
            {
                // 未知/保留类型（0xc1、ext 等）
                ec = make_error_code(UnPackErrorType::eOutRange);
            }
            break;
        }
        }
        if (ec)
            lua_settop(state.lua_state(), stack_top);
    }

    // Lua 表键不能是 nil 或 NaN，lua_rawset 遇到这类 key 会抛 Lua 错误（长跳转）。
    // 在 rawset 前拦截，按解包失败处理，避免错误越过 Unpacker 的清理路径。
    static bool valid_lua_table_key(lua_State *L, int index)
    {
        if (lua_isnil(L, index))
            return false;
        if (lua_type(L, index) == LUA_TNUMBER)
        {
            if (lua_isinteger(L, index))
                return true;
            return !std::isnan(lua_tonumber(L, index));
        }
        return true;
    }

    template <typename T>
    void unpack_table(T &state)
    {
        lua_State *L = state.lua_state();
        if (!lua_checkstack(L, 4))
        {
            ec = make_error_code(UnPackErrorType::eOutRange);
            return;
        }
        // 成功时恰好压入一个 table；失败时回滚到进入前的栈深度并置 ec，
        // 调用方据此判断是否继续，避免在栈操作数不足时调用 lua_rawset/lua_rawseti。
        const int stack_top = lua_gettop(L);
        uint8_t byte = safe_data();
        if (ec)
            return;
        if (byte == (uint8_t)format_t::array32)
        {
            lua_newtable(L);
            safe_incremen();
            std::size_t array_size = 0;
            for (auto i = sizeof(uint32_t); i > 0; --i)
            {
                array_size += uint32_t(safe_data()) << 8 * (i - 1);
                safe_incremen();
            }
            if (ec || array_size > static_cast<std::size_t>(dataEnd_ - dataPointer_))
            {
                ec = make_error_code(UnPackErrorType::eOutRange);
                lua_settop(L, stack_top);
                return;
            }
            for (std::size_t i = 0; i < array_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawseti(L, -2, i + 1);
            }
        }
        else if (byte == (uint8_t)format_t::array16)
        {
            lua_newtable(L);
            safe_incremen();
            std::size_t array_size = 0;
            for (auto i = sizeof(uint16_t); i > 0; --i)
            {
                array_size += uint16_t(safe_data()) << 8 * (i - 1);
                safe_incremen();
            }
            if (ec || array_size > static_cast<std::size_t>(dataEnd_ - dataPointer_))
            {
                ec = make_error_code(UnPackErrorType::eOutRange);
                lua_settop(L, stack_top);
                return;
            }
            for (std::size_t i = 0; i < array_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawseti(L, -2, i + 1);
            }
        }
        else if (byte == (uint8_t)format_t::map32 || byte == (uint8_t)format_t::table)
        {
            lua_newtable(L);
            safe_incremen();
            std::size_t map_size = 0;
            for (auto i = sizeof(uint32_t); i > 0; --i)
            {
                map_size += uint32_t(safe_data()) << 8 * (i - 1);
                safe_incremen();
            }
            // 每个键值对至少占 2 字节（key 1 字节 + value 1 字节）
            if (ec || map_size > static_cast<std::size_t>(dataEnd_ - dataPointer_) / 2)
            {
                ec = make_error_code(UnPackErrorType::eOutRange);
                lua_settop(L, stack_top);
                return;
            }
            for (std::size_t i = 0; i < map_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                if (!valid_lua_table_key(L, -2))
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawset(L, -3);
            }
        }
        else if (byte == (uint8_t)format_t::map16)
        {
            lua_newtable(L);
            safe_incremen();
            std::size_t map_size = 0;
            for (auto i = sizeof(uint16_t); i > 0; --i)
            {
                map_size += uint16_t(safe_data()) << 8 * (i - 1);
                safe_incremen();
            }
            if (ec || map_size > static_cast<std::size_t>(dataEnd_ - dataPointer_) / 2)
            {
                ec = make_error_code(UnPackErrorType::eOutRange);
                lua_settop(L, stack_top);
                return;
            }
            for (std::size_t i = 0; i < map_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                if (!valid_lua_table_key(L, -2))
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawset(L, -3);
            }
        }
        else if (byte >= 0x90 && byte <= 0x9f)
        {
            // fixarray
            lua_newtable(L);
            std::size_t array_size = byte & 0x0f;
            safe_incremen();
            for (std::size_t i = 0; i < array_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawseti(L, -2, i + 1);
            }
        }
        else if (byte >= 0x80 && byte <= 0x8f)
        {
            // fixmap
            lua_newtable(L);
            std::size_t map_size = byte & 0x0f;
            safe_incremen();
            for (std::size_t i = 0; i < map_size; ++i)
            {
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                unpack_stack_proxy(state);
                if (ec)
                {
                    lua_settop(L, stack_top);
                    return;
                }
                if (!valid_lua_table_key(L, -2))
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                    lua_settop(L, stack_top);
                    return;
                }
                lua_rawset(L, -3);
            }
        }
        else
        {
            // 未知/保留类型
            ec = make_error_code(UnPackErrorType::eOutRange);
        }
    }

    // 优化数字解包：使用 read_be_unsigned/read_be_signed
    template <typename T>
    void unpack_number(T &val)
    {
        if constexpr (std::is_arithmetic<T>::value)
        {
            uint8_t byte = safe_data();

            // fixint 正数
            if (byte <= 0x7f)
            {
                val = static_cast<T>(byte);
                safe_incremen();
                return;
            }
            // fixint 负数
            if (byte >= 0xe0)
            {
                val = static_cast<T>(static_cast<int8_t>(byte));
                safe_incremen();
                return;
            }

            // 类型化标记
            if (byte == (uint8_t)format_t::uint64)
            {
                safe_incremen();
                uint64_t u;
                read_be_unsigned(u);
                val = static_cast<T>(u);
            }
            else if (byte == (uint8_t)format_t::uint32)
            {
                safe_incremen();
                uint32_t u;
                read_be_unsigned(u);
                val = static_cast<T>(u);
            }
            else if (byte == (uint8_t)format_t::uint16)
            {
                safe_incremen();
                uint16_t u;
                read_be_unsigned(u);
                val = static_cast<T>(u);
            }
            else if (byte == (uint8_t)format_t::uint8)
            {
                safe_incremen();
                uint8_t u;
                read_be_unsigned(u);
                val = static_cast<T>(u);
            }
            else if (byte == (uint8_t)format_t::int64)
            {
                safe_incremen();
                int64_t i;
                read_be_signed(i);
                val = static_cast<T>(i);
            }
            else if (byte == (uint8_t)format_t::int32)
            {
                safe_incremen();
                int32_t i;
                read_be_signed(i);
                val = static_cast<T>(i);
            }
            else if (byte == (uint8_t)format_t::int16)
            {
                safe_incremen();
                int16_t i;
                read_be_signed(i);
                val = static_cast<T>(i);
            }
            else if (byte == (uint8_t)format_t::int8)
            {
                safe_incremen();
                int8_t i;
                read_be_signed(i);
                val = static_cast<T>(i);
            }
            else if (byte == (uint8_t)format_t::float32)
            {
                safe_incremen();
                if (static_cast<std::size_t>(dataEnd_ - dataPointer_) < sizeof(float))
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                    return;
                }
                float f;
                // 从流中快速 memcpy
                std::memcpy(&f, dataPointer_, sizeof(float));
                safe_incremen(sizeof(float));
                val = static_cast<T>(f);
            }
            else if (byte == (uint8_t)format_t::float64)
            {
                safe_incremen();
                if (static_cast<std::size_t>(dataEnd_ - dataPointer_) < sizeof(double))
                {
                    ec = make_error_code(UnPackErrorType::eOutRange);
                    return;
                }
                double d;
                std::memcpy(&d, dataPointer_, sizeof(double));
                safe_incremen(sizeof(double));
                val = static_cast<T>(d);
            }
            else
            {
                ec = make_error_code(UnPackErrorType::eOutRange);
            }
        }
    }

private:
    const uint8_t *dataPointer_;
    const uint8_t *dataEnd_;
};

// ----- unpack_type 特化（委托给 unpack_number） -----

template <>
inline void Unpacker::unpack_type(int8_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(int16_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(int32_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(int64_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(uint8_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(uint16_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(uint32_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(uint64_t &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(std::nullptr_t & /*值*/)
{
    safe_incremen();
}
template <>
inline void Unpacker::unpack_type(bool &value)
{
    if (safe_data() == (uint8_t)format_t::false_bool)
    {
        value = false;
        safe_incremen();
    }
    else if (safe_data() == (uint8_t)format_t::true_bool)
    {
        value = true;
        safe_incremen();
    }
    else
    {
        unpack_number(value);
    }
}
template <>
inline void Unpacker::unpack_type(float &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(double &value)
{
    unpack_number(value);
}
template <>
inline void Unpacker::unpack_type(std::string &value)
{
    std::size_t strSize = 0;
    uint8_t byte = safe_data();

    if (byte >= 0xa0 && byte <= 0xbf)
    {
        strSize = byte & 0x1f;
        safe_incremen();
    }
    else if (byte == (uint8_t)format_t::str32)
    {
        safe_incremen();
        uint32_t len32 = 0;
        read_be_unsigned(len32);
        strSize = len32;
    }
    else if (byte == (uint8_t)format_t::str16)
    {
        safe_incremen();
        uint16_t len16 = 0;
        read_be_unsigned(len16);
        strSize = len16;
    }
    else if (byte == (uint8_t)format_t::str8)
    {
        safe_incremen();
        uint8_t len;
        read_be_unsigned(len);
        strSize = len;
    }
    else
    {
        ec = make_error_code(UnPackErrorType::eOutRange);
        return;
    }

    if (ec)
        return;
    if (strSize <= static_cast<std::size_t>(dataEnd_ - dataPointer_))
    {
        value = std::string{dataPointer_, dataPointer_ + strSize};
        safe_incremen(strSize);
    }
    else
    {
        ec = make_error_code(UnPackErrorType::eOutRange);
    }
}
template <>
inline void Unpacker::unpack_type(std::vector<uint8_t> &value)
{
    std::size_t binSize = 0;
    uint8_t byte = safe_data();

    if (byte == (uint8_t)format_t::bin32)
    {
        safe_incremen();
        uint32_t len32 = 0;
        read_be_unsigned(len32);
        binSize = len32;
    }
    else if (byte == (uint8_t)format_t::bin16)
    {
        safe_incremen();
        uint16_t len16 = 0;
        read_be_unsigned(len16);
        binSize = len16;
    }
    else if (byte == (uint8_t)format_t::bin8)
    {
        safe_incremen();
        uint8_t len;
        read_be_unsigned(len);
        binSize = len;
    }
    else
    {
        ec = make_error_code(UnPackErrorType::eOutRange);
        return;
    }

    if (ec)
        return;
    if (binSize <= static_cast<std::size_t>(dataEnd_ - dataPointer_))
    {
        value = std::vector<uint8_t>{dataPointer_, dataPointer_ + binSize};
        safe_incremen(binSize);
    }
    else
    {
        ec = make_error_code(UnPackErrorType::eOutRange);
    }
}

// ----- 自由 unpack 函数（未改动） -----

template <typename... Args>
std::tuple<Args...> unpack(const uint8_t *dataStart, const std::size_t size, std::error_code &ec)
{
    auto unpacker = Unpacker(dataStart, size);
    std::tuple<Args...> objs;
    for_each(objs, [&](auto &obj)
             {
                 if constexpr (has_pack<typename std::decay<decltype(obj)>::type>::value)
                     obj.unpack(unpacker);
                 else
                     unpacker(obj);
             });
    ec = unpacker.ec;
    return objs;
}

template <class... Args>
std::tuple<Args...> unpack(const uint8_t *dataStart, const std::size_t size)
{
    std::error_code ec{};
    return unpack<Args...>(dataStart, size, ec);
}

template <class... Args>
std::tuple<Args...> unpack(const std::vector<uint8_t> &data)
{
    std::error_code ec;
    return unpack<Args...>(data.data(), data.size(), ec);
}

template <class... Args>
std::tuple<Args...> unpack(const std::vector<uint8_t> &data, std::error_code &ec)
{
    return unpack<Args...>(data.data(), data.size(), ec);
}

// Lua 解包：把每个完整的顶层值压入 state 的 Lua 栈，返回只覆盖这些新值的 variadic_args。
// 失败时 ec 置为 eOutRange 且失败值不留下部分结果；此前已完整解出的值仍在返回值中。
// 调用方用完需自行把栈恢复到调用前深度；2 参数重载不暴露 ec。
sol::variadic_args unpack(sol::state_view &state, const uint8_t *dataStart, const std::size_t size, std::error_code &ec);
sol::variadic_args unpack(sol::state_view &state, const uint8_t *dataStart, const std::size_t size);
sol::variadic_args unpack(sol::state_view &state, const std::vector<uint8_t> &data, std::error_code &ec);
sol::variadic_args unpack(sol::state_view &state, const std::vector<uint8_t> &data);

}
} // export
