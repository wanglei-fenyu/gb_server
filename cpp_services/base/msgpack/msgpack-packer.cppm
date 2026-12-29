// ============================================================================
// gb.base.msgpack : packer — Packer 打包器、pack 重载与特化
// ============================================================================
module;
#include <algorithm>
#include <limits>
#include <string_view>
#include <sol/sol.hpp>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

export module gb.base.msgpack : packer;
import :types;
import :traits;
export {
namespace gb::msgpack
{
// ---------- Packer（打包器） ----------
class Packer
{
public:
    template <typename... Args>
    void operator()(const Args &...args)
    {
        (pack_type(std::forward<const Args &>(args)), ...);
    }

    template <typename... Args>
    void process(const Args &...args)
    {
        (pack_type(std::forward<const Args &>(args)), ...);
    }

public:
    const std::vector<uint8_t> &vector() const
    {
        return serializedObj_;
    }

    std::vector<uint8_t> &&move()
    {
        return std::move(serializedObj_);
    }

    void clear()
    {
        serializedObj_.clear();
    }

private:
    template <typename T>
    void pack_type(const T &value)
    {
        if constexpr (std::is_enum<typename std::decay<T>::type>::value)
        {
            pack_type((int32_t)value);
        }
        else if constexpr (is_map<typename std::decay<T>::type>::value)
        {
            pack_map(value);
        }
        else if constexpr (is_containe<typename std::decay<T>::type>::value || is_stdarray<typename std::decay<T>::type>::value)
        {
            pack_array(value);
        }
        else if constexpr (is_stack_proxy<typename std::decay<T>::type>::value)
        {
            pack_stack_proxy(value);
        }
        else if constexpr (has_pack<typename std::decay<T>::type>::value)
        {
            const_cast<T &>(value).pack(*this);
        }
        else if constexpr (std::is_same_v<typename std::decay<T>::type, const char *> || std::is_same_v<typename std::decay<T>::type, std::string_view> || has_constchar<T>::value)
        {
            pack_type(std::string(value));
        }
        else
        {
        }
    }

    template <typename T>
    void pack_type(const std::chrono::time_point<T> &value)
    {
        pack_type(value.time_since_epoch().count());
    }

    template <typename T>
    void pack_array(const T &array)
    {
        const size_t size = array.size();

        if (size <= 15)
        {
            serializedObj_.emplace_back(uint8_t(0x90 | size));
        }
        else if (size <= 0xffff)
        {
            serializedObj_.emplace_back((uint8_t)format_t::array16);
            for (auto i = sizeof(uint16_t); i > 0; --i)
            {
                serializedObj_.emplace_back(uint8_t(size >> (8 * (i - 1)) & 0xff));
            }
        }
        else if (size <= 0xffffffff)
        {
            serializedObj_.emplace_back((uint8_t)format_t::array32);
            for (auto i = sizeof(uint32_t); i > 0; --i)
            {
                serializedObj_.emplace_back(uint8_t(size >> (8 * (i - 1)) & 0xff));
            }
        }
        else
        {
            return;
        }

        for (const auto &item : array)
        {
            pack_type(item);
        }
    }

    template <typename T>
    void pack_map(const T &map)
    {
        const size_t size = map.size();

        if (size <= 15)
        {
            serializedObj_.emplace_back(uint8_t(0x80 | size));
        }
        else if (size <= 0xffff)
        {
            serializedObj_.emplace_back((uint8_t)format_t::map16);
            for (auto i = sizeof(uint16_t); i > 0; --i)
            {
                serializedObj_.emplace_back(uint8_t(size >> (8 * (i - 1)) & 0xff));
            }
        }
        else if (size <= 0xffffffff)
        {
            serializedObj_.emplace_back((uint8_t)format_t::map32);
            for (auto i = sizeof(uint32_t); i > 0; --i)
            {
                serializedObj_.emplace_back(uint8_t(size >> (8 * (i - 1)) & 0xff));
            }
        }
        else
        {
            return;
        }

        for (auto &item : map)
        {
            pack_type(std::get<0>(item));
            pack_type(std::get<1>(item));
        }
    }

    template <typename T>
    void pack_table(const T &table)
    {
        serializedObj_.emplace_back((uint8_t)format_t::table);
        size_t index = serializedObj_.size();
        size_t count = 0;
        size_t offset = 0;
        for (int i = sizeof(uint32_t); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(0));
        }
        for (auto it = table.begin(); it != table.end(); ++it)
        {
            count++;
            auto &p = *it;
            pack_stack_proxy(p.first);
            pack_stack_proxy(p.second);
        }

        for (auto i = sizeof(uint32_t); i > 0; --i)
        {
            serializedObj_[index + offset] = (uint8_t(count >> (8 * (i - 1)) & 0xff));
            offset++;
        }
    }

    template <typename T>
    void pack_stack_proxy(const T &obj)
    {
        auto type = obj.get_type();
        switch (type)
        {
        case sol::type::lua_nil:
            pack_type(nullptr);
            break;
        case sol::type::number:
            obj.push();
            if (lua_isinteger(obj.lua_state(), -1))
            {
                pack_type(obj.template as<int64_t>());
            }
            else
            {
                pack_type(obj.template as<double>());
            }
            lua_pop(obj.lua_state(), 1);
            break;
        case sol::type::string:
            pack_type(obj.template as<std::string>());
            break;
        case sol::type::boolean:
            pack_type(obj.template as<bool>());
            break;
        case sol::type::table:
            obj.push();
            pack_table(sol::table(obj.lua_state(), -1));
            lua_pop(obj.lua_state(), 1);
            break;
        case sol::type::userdata:
            if (obj.template is<MsgPackBase>())
            {
                MsgPackBase &msg_base = obj.template as<MsgPackBase>();
                msg_base.pack(*this);
            }
            break;
        default:
            break;
        }
    }

private:
    std::vector<uint8_t> serializedObj_;
};

// ----- pack_type 特化（带 fix 类型、无位集） -----

template <>
inline void Packer::pack_type(const int8_t &value)
{
    if (value >= -32 && value <= -1)
    {
        serializedObj_.emplace_back(uint8_t(0xe0 + 32 + value));
    }
    else if (value >= 0 && value <= 0x7f)
    {
        serializedObj_.emplace_back(uint8_t(value));
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::int8);
        serializedObj_.emplace_back(static_cast<uint8_t>(value));
    }
}

template <>
inline void Packer::pack_type(const int16_t &value)
{
    if (value <= std::numeric_limits<int8_t>::max() && value >= std::numeric_limits<int8_t>::min())
    {
        pack_type(int8_t(value));
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::int16);
        auto serialize_val = static_cast<uint16_t>(value);
        for (int i = sizeof(value); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(serialize_val >> (8 * (i - 1)) & 0xff));
        }
    }
}

template <>
inline void Packer::pack_type(const int32_t &value)
{
    if (value <= std::numeric_limits<int16_t>::max() && value >= std::numeric_limits<int16_t>::min())
    {
        pack_type((int16_t)value);
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::int32);
        auto serialize_val = static_cast<uint32_t>(value);
        for (int i = sizeof(value); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(serialize_val >> (8 * (i - 1)) & 0xff));
        }
    }
}

template <>
inline void Packer::pack_type(const int64_t &value)
{
    if (value <= std::numeric_limits<int32_t>::max() && value >= std::numeric_limits<int32_t>::min())
    {
        pack_type((int32_t)value);
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::int64);
        auto serialize_val = static_cast<uint64_t>(value);
        for (int i = sizeof(value); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(serialize_val >> (8 * (i - 1)) & 0xff));
        }
    }
}

template <>
inline void Packer::pack_type(const uint8_t &value)
{
    if (value <= 0x7f)
    {
        serializedObj_.emplace_back(value);
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::uint8);
        serializedObj_.emplace_back(value);
    }
}

template <>
inline void Packer::pack_type(const uint16_t &value)
{
    if (value > std::numeric_limits<uint8_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::uint16);
        for (auto i = sizeof(value); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(value >> (8 * (i - 1)) & 0xff));
        }
    }
    else
    {
        pack_type(uint8_t(value));
    }
}

template <>
inline void Packer::pack_type(const uint32_t &value)
{
    if (value > std::numeric_limits<uint16_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::uint32);
        for (auto i = sizeof(value); i > 0U; --i)
        {
            serializedObj_.emplace_back(uint8_t(value >> (8 * (i - 1)) & 0xff));
        }
    }
    else
    {
        pack_type(uint16_t(value));
    }
}

template <>
inline void Packer::pack_type(const uint64_t &value)
{
    if (value > std::numeric_limits<uint32_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::uint64);
        for (auto i = sizeof(value); i > 0U; --i)
        {
            serializedObj_.emplace_back(uint8_t(value >> (8 * (i - 1)) & 0xff));
        }
    }
    else
    {
        pack_type(uint32_t(value));
    }
}

template <>
inline void Packer::pack_type(const float &value)
{
    int32_t i = (int32_t)value;
    if (float(i) == value)
    {
        pack_type(i);
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::float32);
        uint8_t *s = (uint8_t *)&value;
        for (auto i = 0; i < sizeof(float); ++i)
        {
            serializedObj_.emplace_back(s[i]);
        }
    }
}

template <>
inline void Packer::pack_type(const double &value)
{
    int64_t i = (int64_t)value;
    if (double(i) == value)
    {
        pack_type(i);
    }
    else
    {
        serializedObj_.emplace_back((uint8_t)format_t::float64);
        uint8_t *s = (uint8_t *)&value;
        for (auto i = 0; i < sizeof(double); ++i)
        {
            serializedObj_.emplace_back(s[i]);
        }
    }
}

template <>
inline void Packer::pack_type(const std::nullptr_t &none)
{
    serializedObj_.emplace_back((uint8_t)format_t::nil);
}

template <>
inline void Packer::pack_type(const bool &value)
{
    if (value)
        serializedObj_.emplace_back((uint8_t)format_t::true_bool);
    else
        serializedObj_.emplace_back((uint8_t)format_t::false_bool);
}

template <>
inline void Packer::pack_type(const std::string &str)
{
    const size_t len = str.size();

    if (len <= 31)
    {
        serializedObj_.emplace_back(uint8_t(0xa0 | len));
    }
    else if (len <= 0xff)
    {
        serializedObj_.emplace_back((uint8_t)format_t::str8);
        serializedObj_.emplace_back(uint8_t(len));
    }
    else if (len <= 0xffff)
    {
        serializedObj_.emplace_back((uint8_t)format_t::str16);
        for (auto i = sizeof(uint16_t); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(len >> (8 * (i - 1)) & 0xff));
        }
    }
    else if (len <= 0xffffffff)
    {
        serializedObj_.emplace_back((uint8_t)format_t::str32);
        for (auto i = sizeof(uint32_t); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(len >> (8 * (i - 1)) & 0xff));
        }
    }
    else
    {
        return;
    }

    for (const auto &c : str)
    {
        serializedObj_.emplace_back(uint8_t(c));
    }
}

template <>
inline void Packer::pack_type(const std::vector<uint8_t> &data)
{
    if (data.size() < std::numeric_limits<uint8_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::bin8);
        serializedObj_.emplace_back((uint8_t)data.size());
    }
    else if (data.size() < std::numeric_limits<uint16_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::bin16);
        for (int i = sizeof(uint16_t); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(data.size() >> (8 * (i - 1)) & 0xff));
        }
    }
    else if (data.size() < std::numeric_limits<uint32_t>::max())
    {
        serializedObj_.emplace_back((uint8_t)format_t::bin32);
        for (int i = sizeof(uint32_t); i > 0; --i)
        {
            serializedObj_.emplace_back(uint8_t(data.size() >> (8 * (i - 1)) & 0xff));
        }
    }
    else
    {
        return;
    }

    for (const auto &b : data)
    {
        serializedObj_.emplace_back(b);
    }
}

// ----- 自由 pack 函数（未改动） -----

template <typename... Args>
std::vector<uint8_t> pack(Args &...args)
{
    auto packer = Packer{};
    auto args_tuple = std::forward_as_tuple(std::forward<Args>(args)...);
    for_each(args_tuple, [&](auto &obj)
             {
                 if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::variadic_args>::value)
                 {
                     for (int i = 0; i < obj.size(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::protected_function_result>::value)
                 {
                     for (int i = 0; i < obj.return_count(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (has_pack<typename std::decay<decltype(obj)>::type>::value)
                 {
                     obj.pack(packer);
                 }
                 else
                 {
                     packer(obj);
                 }
             });
    return std::move(packer.move());
}

template <typename... Args>
std::vector<uint8_t> pack(Args &&...args)
{
    auto packer = Packer{};
    auto args_tuple = std::forward_as_tuple(std::forward<Args>(args)...);
    for_each(args_tuple, [&](auto &obj)
             {
                 if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::variadic_args>::value)
                 {
                     for (int i = 0; i < obj.size(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::protected_function_result>::value)
                 {
                     for (int i = 0; i < obj.return_count(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (has_pack<typename std::decay<decltype(obj)>::type>::value)
                 {
                     obj.pack(packer);
                 }
                 else
                 {
                     packer(obj);
                 }
             });
    return std::move(packer.move());
}

template <typename... Args>
std::vector<uint8_t> pack(std::tuple<Args...> &args)
{
    auto packer = Packer{};
    for_each(std::forward<std::tuple<Args...>>(args), [&](auto &obj)
             {
                 if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::variadic_args>::value)
                 {
                     for (int i = 0; i < obj.size(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::protected_function_result>::value)
                 {
                     for (int i = 0; i < obj.return_count(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (has_pack<typename std::decay<decltype(obj)>::type>::value)
                 {
                     obj.pack(packer);
                 }
                 else
                 {
                     packer(obj);
                 }
             });
    return std::move(packer.move());
}

template <typename... Args>
std::vector<uint8_t> pack(std::tuple<Args...> &&args)
{
    auto packer = Packer{};
    for_each(std::forward<std::tuple<Args...>>(args), [&](auto &obj)
             {
                 if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::variadic_args>::value)
                 {
                     for (int i = 0; i < obj.size(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (std::is_same<typename std::decay<decltype(obj)>::type, sol::protected_function_result>::value)
                 {
                     for (int i = 0; i < obj.return_count(); i++)
                         packer(obj[i]);
                 }
                 else if constexpr (has_pack<typename std::decay<decltype(obj)>::type>::value)
                 {
                     obj.pack(packer);
                 }
                 else
                 {
                     packer(obj);
                 }
             });
    return std::move(packer.move());
}

std::vector<uint8_t> pack(sol::variadic_args &args);
std::vector<uint8_t> pack(sol::variadic_args &&args);
std::vector<uint8_t> pack(sol::protected_function_result &args);
std::vector<uint8_t> pack(sol::protected_function_result &&args);
}
} // export
