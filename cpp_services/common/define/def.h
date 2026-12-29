#pragma once
// ============================================================================
// common/define/def.h — 平台与编译期配置（S2 起不再定义函数式宏）
//
// 已移除：
//   - NAMESPACE_BEGIN/END → 直接写 namespace
//   - NON_COPYABLE(T)     → 在类内显式 = delete
//   - engine_stricmp/access/strncpy → 未使用
//   - MY_DEBUG_MODE       → gb::kMyDebugMode（编译期常量）
// ============================================================================

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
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

#include <climits>
#include <string>
#include <map>
#include <vector>
#include <iostream>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#define PLATFORM_WIN32			0
#define PLATFORM_UNIX			1

#if defined( __WIN32__ ) || defined( WIN32 ) || defined( _WIN32 )
#  define ENGINE_PLATFORM PLATFORM_WIN32
#else
#  define ENGINE_PLATFORM PLATFORM_UNIX
#endif

#if ENGINE_PLATFORM != PLATFORM_WIN32
#include <string.h>
#include <stdint.h>

#else

#ifndef FD_SETSIZE
#define FD_SETSIZE      1024
#endif

#include <Ws2tcpip.h>

typedef unsigned __int64	uint64;
typedef unsigned __int32	uint32;

#endif

#if ENGINE_PLATFORM != PLATFORM_WIN32
#define SOCKET int
#define INVALID_SOCKET -1
typedef uint64_t	uint64;
typedef uint32_t	uint32;
#endif

namespace gb
{
// 是否为带调试信息的构建（MSVC _DEBUG 或 GCC/Clang 未开优化）
#if (defined(_MSC_VER) && defined(_DEBUG)) || (defined(__GNUC__) && !defined(__OPTIMIZE__))
inline constexpr bool kMyDebugMode = true;
#else
inline constexpr bool kMyDebugMode = false;
#endif
} // namespace gb

// ---------------------------------------------------------------------------
// OnTick(elapsed) 的 elapsed 语义选择（切换 tick 时间推进方式，二选一）
//
//   TICK_FIXED_STEP     固定步长（默认）：elapsed 恒定 = 帧时长（frame_duration_）
//                       → 确定性、物理稳定、可回放/观战/反作弊
//                         逻辑时间最多落后真实时间一帧（卡顿走慢，客户端插值掩盖）
//   TICK_REAL_INTERVAL  真实间隔：elapsed = 距上次 tick 调用的真实时间差
//                       → 位移精确等于真实时间（卡顿首 tick 大 delta，补帧 ≈0）
//                         大步长有穿透风险、破坏确定性
//
// 切换方式：注释/取消注释下面的宏即可；两者都不定义时默认 TICK_FIXED_STEP
// ---------------------------------------------------------------------------
#if !defined(TICK_FIXED_STEP) && !defined(TICK_REAL_INTERVAL)
#define TICK_FIXED_STEP
#endif
