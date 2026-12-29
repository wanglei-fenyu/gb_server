// ============================================================================
// gb.base.define : constants — 时间类型别名与调试开关/固定宽度整数别名
// ============================================================================
module;
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif
#else
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <unistd.h>
#endif
#if defined(_WIN32)
#include <Ws2tcpip.h>
#else
#include <string.h>
#include <stdint.h>
#endif
#include <climits>
#include <cstdint>

export module gb.base.define : constants;
export {
namespace gb
{
#if (defined(_MSC_VER) && defined(_DEBUG)) || (defined(__GNUC__) && !defined(__OPTIMIZE__))
inline constexpr bool kMyDebugMode = true;
#else
inline constexpr bool kMyDebugMode = false;
#endif
} // namespace gb

#if defined(_WIN32)
typedef unsigned __int64 uint64;
typedef unsigned __int32 uint32;
#else
typedef uint64_t uint64;
typedef uint32_t uint32;
#endif
} // export
