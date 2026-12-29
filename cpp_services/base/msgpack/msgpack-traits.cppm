// ============================================================================
// gb.base.msgpack : traits — 类型特征（is_containe/is_map/...）与 for_each
// ============================================================================
module;
#include <algorithm>
#include <sol/sol.hpp>
#include <array>
#include <cstddef>
#include <list>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module gb.base.msgpack : traits;
export {
namespace gb::msgpack
{
// ---------- 类型特征（未改动） ----------
template <typename T>
struct is_containe : public std::false_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::vector<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::list<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::map<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::set<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::unordered_map<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_containe<std::unordered_set<T, Alloc>> : public std::true_type
{
};

template <typename T>
struct is_stdarray : public std::false_type
{
};

template <typename T, std::size_t N>
struct is_stdarray<std::array<T, N>> : public std::true_type
{
};

template <typename T>
struct is_map : public std::false_type
{
};

template <typename T, typename Alloc>
struct is_map<std::map<T, Alloc>> : public std::true_type
{
};

template <typename T, typename Alloc>
struct is_map<std::unordered_map<T, Alloc>> : public std::true_type
{
};

template <typename T>
struct is_stack_proxy : public std::false_type
{
};

template <>
struct is_stack_proxy<sol::stack_proxy> : public std::true_type
{
};

template <>
struct is_stack_proxy<sol::state_view> : public std::true_type
{
};

template <>
struct is_stack_proxy<sol::state> : public std::true_type
{
};

template <typename T, typename = void>
struct has_pack : std::false_type
{
};

template <typename T>
struct has_pack<T, std::void_t<decltype(&T::pack)>> : std::true_type
{
};

template <typename T>
struct has_constchar : public std::false_type
{
};

template <>
struct has_constchar<const char *> : public std::true_type
{
};

template <size_t N>
struct has_constchar<const char[N]> : public std::true_type
{
};

template <size_t N>
struct has_constchar<char[N]> : public std::true_type
{
};

template <size_t N>
struct has_constchar<const char (&)[N]> : public std::true_type
{
};

template <size_t N>
struct has_constchar<char (&)[N]> : public std::true_type
{
};

template <size_t Idx = 0, typename F, typename... Args>
inline void for_each(std::tuple<Args...> &&tue, F &&f)
{
    if constexpr (Idx < sizeof...(Args))
    {
        f(std::get<Idx>(tue));
        for_each<Idx + 1, F, Args...>(tue, std::move(f));
    }
}

template <size_t Idx = 0, typename F, typename... Args>
inline void for_each(std::tuple<Args...> &tue, F &&f)
{
    if constexpr (Idx < sizeof...(Args))
    {
        f(std::get<Idx>(tue));
        for_each<Idx + 1, F, Args...>(tue, std::move(f));
    }
}
}
} // export
