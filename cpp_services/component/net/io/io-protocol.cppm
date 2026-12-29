// ============================================================================
// gb.net.io : protocol — MsgMode 与 30 字节 Meta 协议头
// ============================================================================
module;
#include <source_location>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <google/protobuf/io/zero_copy_stream_impl.h>

export module gb.net.io : protocol;
import gb.base.buffer;
import gb.base.define;
import gb.base.log;
import gb.base.msgpack;
import gb.net.base;
import gb.net.stream;
import gb.base.proto_fwd;
export {
namespace gb
{

enum MsgMode : uint8_t
{
    Msg      = 0, // 普通消息
    Request  = 1,
    Response = 2,
};

/// ═══════════════════════════════════════════════════════════════════════
/// Meta — 消息头
///
/// user_unique_id 是用户/玩家标识（玩家 ID / NPC ID），完整 64 位。
/// 玩家当前所在场景 ID 通过 PlayerSceneMap 在服务端内存中映射。
///
/// 线协议固定 30 字节（kMetaWireSize），TCP/KCP 帧与 NATS 消息体前缀一致。
/// trace 不走 Meta：NATS 用消息头 X-Trace-Id，TCP/KCP 帧不传播帧内 trace。
///
/// 使用 #pragma pack(1) 确保紧凑布局（1字节对齐）
/// ═══════════════════════════════════════════════════════════════════════
inline constexpr size_t kMetaWireSize = 1 + 8 + 4 + 1 + 8 + 8; // 30，固定头

#pragma pack(push, 1)
struct Meta
{
    MsgMode      mode{Msg};         // 消息模式 msg rpc rpc回复
    uint64_t     user_unique_id{0}; // 用户/玩家唯一标识（上下文）
    uint32_t     type{0};           // 消息类型
    CompressType compress_type{CompressTypeNone};   // 压缩类型
    uint64_t     method{0};         // rpc方法
    uint64_t     sequence{0};       // rpc序列号
};
#pragma pack(pop)

static_assert(sizeof(Meta) == kMetaWireSize, "Meta 必须固定 30 字节，与线协议一致");

inline bool ReadMeta(google::protobuf::io::ZeroCopyInputStream* input, Meta& meta, size_t meta_size) {
    // 只接受固定 30 字节 Meta；其余长度一律拒绝，禁止按报文声明长度越界拷贝
    if (input == nullptr || meta_size != kMetaWireSize)
    {
        gb::log::Error(std::source_location::current(), "ReadMeta: invalid meta_size={} (expected {})", meta_size, kMetaWireSize);
        return false;
    }

    // ReadBuffer 是按 TCP 读边界分块的，Meta 可能跨多块；
    // 逐块拼接，最后退回当前块中属于消息体的多余字节。
    char   buf[sizeof(Meta)]{};
    size_t got = 0;
    while (got < meta_size)
    {
        const void* data = nullptr;
        int         size = 0;
        if (!input->Next(&data, &size) || data == nullptr || size <= 0)
        {
            gb::log::Error(std::source_location::current(), "ReadMeta: insufficient data, got={}, need={}", got, meta_size);
            return false;
        }
        const size_t take = std::min(static_cast<size_t>(size), meta_size - got);
        std::memcpy(buf + got, data, take);
        got += take;
        if (take < static_cast<size_t>(size))
        {
            input->BackUp(size - static_cast<int>(take));
            break;
        }
    }
    std::memcpy(&meta, buf, meta_size);
    return true;
}


}
} // export
