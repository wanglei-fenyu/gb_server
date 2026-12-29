// ============================================================================
// gb.base.define : resource_counter — 资源计数器标签与类型化原子计数模板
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
#include <atomic>
#include <chrono>

export module gb.base.define : resource_counter;
export {
namespace gb
{
// 资源计数器标签：每个标签对应一个进程内唯一计数器（原 DEF_RESOURCE_COUNTER 宏）
namespace resource_tag
{
struct ByteStream {};
struct TcpTransport {};
struct SslTransport {};
struct KcpTransport {};
struct Listener {};
} // namespace resource_tag

template <typename Tag>
inline std::atomic<int>& ResourceCounter()
{
    static std::atomic<int> counter{0};
    return counter;
}

template <typename Tag>
inline int ResourceCounterInc()
{
    return ResourceCounter<Tag>().fetch_add(1);
}

template <typename Tag>
inline int ResourceCounterDec()
{
    return ResourceCounter<Tag>().fetch_sub(1);
}

template <typename Tag>
inline int ResourceCounterGet()
{
    return ResourceCounter<Tag>().load();
}

using time_point_t = std::chrono::steady_clock::time_point;
using duration_t = std::chrono::steady_clock::duration;

} // namespace gb
} // export
