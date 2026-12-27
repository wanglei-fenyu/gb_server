#pragma once
#include "buffer/compressed_def.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include "log/log.h"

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
/// 使用 #pragma pack(1) 确保紧凑布局（1字节对齐）
/// ═══════════════════════════════════════════════════════════════════════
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




inline bool ReadMeta(google::protobuf::io::ZeroCopyInputStream* input, Meta& meta, size_t meta_size) {
    // meta 必须是完整且精确的 Meta 结构，禁止按报文声明长度越界拷贝
    if (input == nullptr || meta_size != sizeof(Meta))
    {
        LOG_ERROR("ReadMeta: invalid meta_size={} (expected {})", meta_size, sizeof(Meta));
        return false;
    }

    // ReadBuffer 是按 TCP 读边界分块的，30 字节 Meta 可能跨多块；
    // 逐块拼接，最后退回当前块中属于消息体的多余字节。
    char   buf[sizeof(Meta)];
    size_t got = 0;
    while (got < meta_size)
    {
        const void* data = nullptr;
        int         size = 0;
        if (!input->Next(&data, &size) || data == nullptr || size <= 0)
        {
            LOG_ERROR("ReadMeta: insufficient data, got={}, need={}", got, meta_size);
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
    std::memcpy(&meta, buf, sizeof(Meta));
    return true;
}


}