// ============================================================================
// gb.base.define — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：define/define.h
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
#include <string>
#include <map>
#include <vector>
#include <iostream>
#include <atomic>
#include <chrono>
#include <cstdint>

export module gb.base.define;
export {
// ============================================================================
// common/define/define.h — 网络通用枚举/连接标识与资源计数器
//
// S2 起本文件不再引入 asio/boost.asio 头与日志头，也不再定义函数式宏：
//   - asio 适配与类型别名（IoService/Socket/Endpoint 等）见 network/asio_def.h
//   - 日志改为 log/log.h、log/net_log_help.h 中的函数模板
//   - 资源计数器改为 gb::ResourceCounter<tag>() 模板（tag 定义在本文件）
// ============================================================================

namespace gb
{

enum class NET_STSTUS : int8_t
{
    STATUS_INIT       = 0,
    STATUS_CONNECTING = 1,
    STATUS_CONNECTED  = 2,
    STATUS_CLOSED     = 3,
};


enum class NET_TYPE :int8_t
{
    NT_SERVER = 0,
    NT_CLIENT = 1,
    NT_NATS   = 2,        //消息中间件
};

enum class CONNECT_TYPE :int8_t
{
    CT_GATEWAY = 0,
    CT_LOGIN   = 1,
    CT_SCENE   = 2,
    CT_DB      = 3,
};

// 连接标识：高 32 位 = 连接类型（CONNECT_TYPE 枚举值），低 32 位 = 服务器实例 ID
// 一个 Client 可用 key 区分多个同类连接（如网关同时连多个场景服）
union ConnectId
{
    struct { uint64_t id : 32; uint64_t type : 32; };
    uint64_t value;

    static constexpr uint64_t Make(uint32_t type, uint32_t id)
    {
        return (static_cast<uint64_t>(type) << 32) | static_cast<uint64_t>(id);
    }
    constexpr uint32_t GetType() const
    {
        return static_cast<uint32_t>(value >> 32);
    }
    constexpr uint32_t GetId() const
    {
        return static_cast<uint32_t>(value & 0xFFFFFFFFull); //ull = unsigned long long
    }
};

// 传输层类型:ByteStream 构造时按此选择 ITransport 实现
enum class TRANSPORT_TYPE :int8_t
{
    TCP = 0,
    SSL = 1,
    KCP = 2,
};


enum NET_ErrorCode {
    NET_SUCCESS = 0,
    NET_ERROR_PARSE_REQUEST_MESSAGE = 1,
    NET_ERROR_PARSE_RESPONSE_MESSAGE = 2,
    NET_ERROR_UNCOMPRESS_MESSAGE = 3,
    NET_ERROR_COMPRESS_TYPE = 4,
    NET_ERROR_NOT_SPECIFY_METHOD_NAME = 5,
    NET_ERROR_PARSE_METHOD_NAME = 6,
    NET_ERROR_FOUND_SERVICE = 7,
    NET_ERROR_FOUND_METHOD = 8,
    NET_ERROR_CHANNEL_BROKEN = 9,
    NET_ERROR_CONNECTION_CLOSED = 10,
    NET_ERROR_REQUEST_TIMEOUT = 11, // 请求超时
    NET_ERROR_REQUEST_CANCELED = 12, // 请求已取消
    NET_ERROR_SERVER_UNAVAILABLE = 13, // 服务器不健康
    NET_ERROR_SERVER_UNREACHABLE = 14, // 服务器不可达
    NET_ERROR_SERVER_SHUTDOWN = 15,
    NET_ERROR_SEND_BUFFER_FULL = 16,
    NET_ERROR_SERIALIZE_REQUEST = 17,
    NET_ERROR_SERIALIZE_RESPONSE = 18,
    NET_ERROR_RESOLVE_ADDRESS = 19,
    NET_ERROR_CREATE_STREAM = 20,
    NET_ERROR_NOT_IN_RUNNING = 21,
    NET_ERROR_SERVER_BUSY = 22,

    // 监听器错误码
    NET_ERROR_TOO_MANY_OPEN_FILES = 101,

    NET_ERROR_UNKNOWN = 999,
    NET_ERROR_FROM_USER = 1000,
};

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
