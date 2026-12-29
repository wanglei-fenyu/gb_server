// ============================================================================
// gb.base.define : net — 网络通用枚举、连接标识与错误码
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

export module gb.base.define : net;
export {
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

} // namespace gb
} // export
