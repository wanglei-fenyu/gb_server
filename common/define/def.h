#pragma once 
#define NAMESPACE_BEGIN(name) namespace name {
#define NAMESPACE_END }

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
#pragma once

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
#define engine_stricmp strcasecmp
#define engine_access access
#define engine_strncpy(dest, destsz, src, srcsz) strncpy(dest, src, srcsz)

#else
#define engine_stricmp _stricmp
#define engine_access _access
#define engine_strncpy(dest, destsz, src, srcsz) strncpy_s(dest, destsz, src, srcsz)

#endif

#if ENGINE_PLATFORM != PLATFORM_WIN32

#define SOCKET int
#define INVALID_SOCKET -1

#include <stdint.h>
typedef uint64_t	uint64;
typedef uint32_t	uint32;

#else

#ifndef FD_SETSIZE
#define FD_SETSIZE      1024
#endif

#include <Ws2tcpip.h>

typedef unsigned __int64	uint64;
typedef unsigned __int32	uint32;

#endif 

#if defined(_MSC_VER) && defined(_DEBUG)
    #define MY_DEBUG_MODE 1
#elif defined(__GNUC__) && !defined(__OPTIMIZE__)
    #define MY_DEBUG_MODE 1
#else
    #define MY_DEBUG_MODE 0
#endif

#define NON_COPYABLE(TypeName)    \
    TypeName(const TypeName&)                  = delete; \
    const TypeName& operator=(const TypeName&) = delete;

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