#pragma once
#include "buffer/compressed_def.h"
#include <cstdint>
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

    const void* data = nullptr;
    int size = 0;

    // 获取数据块
    if (!input->Next(&data, &size) || data == nullptr || size < 0 || static_cast<size_t>(size) < meta_size)
    {
        LOG_ERROR("ReadMeta: insufficient data, size={}, need={}", size, meta_size);
        return false;
    }

    std::memcpy(&meta, data, sizeof(Meta));

    // 退回未使用的数据
    if (size > static_cast<int>(meta_size))
    {
        input->BackUp(size - static_cast<int>(meta_size));
    }

    return true;
}


}