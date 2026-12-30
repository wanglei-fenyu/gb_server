// ============================================================================
// gb.net.stream : protocol — 消息头常量、MessageHeader 与校验
// ============================================================================
module;
#include <cstdint>

export module gb.net.stream : protocol;
import gb.base.buffer;
import gb.base.define;
import gb.net.base;
export {
namespace gb
{
inline constexpr uint32_t MESSAGE_HEAD_MAGIC = 322122u;
inline constexpr int64_t MESSAGE_MAX_META_SIZE    = 1024;
inline constexpr int64_t MESSAGE_MAX_MESSAGE_SIZE = 16 * 1024 * 1024;
}

namespace gb
{


	struct MessageHeader {
    union {
        char    magic_str[4];
        uint32_t  magic_str_value;
    };                      // 4 字节
    int32_t   meta_size;    // 4 字节
    int64_t   data_size;    // 8 字节
    int64_t   message_size; // 8 字节：message_size = meta_size + data_size，用于校验

    MessageHeader() :
        magic_str_value(MESSAGE_HEAD_MAGIC)
        , meta_size(0), data_size(0), message_size(0) {}

    bool CheckMagicString() const
    {
        return magic_str_value == MESSAGE_HEAD_MAGIC;
    }
};

/// 校验消息头合法性（魔数、非负、上限、三段一致）。
/// 失败时通过 reason 返回可读原因；调用方必须断开连接，不能继续解析。
inline bool ValidateMessageHeader(const MessageHeader& header, const char** reason = nullptr)
{
    auto fail = [reason](const char* r) {
        if (reason)
            *reason = r;
        return false;
    };

    if (!header.CheckMagicString())
        return fail("magic mismatch");

    const int64_t meta_size    = header.meta_size;
    const int64_t data_size    = header.data_size;
    const int64_t message_size = header.message_size;

    // meta_size 允许为 0（纯数据帧，传输层通用能力）；进入业务分发时
    // ReadMeta 仍会校验 meta_size == sizeof(Meta)=30，非法帧会被断链
    if (meta_size < 0 || data_size < 0 || message_size <= 0)
        return fail("negative or zero size");
    if (meta_size > MESSAGE_MAX_META_SIZE)
        return fail("meta_size exceeds limit");
    if (message_size > MESSAGE_MAX_MESSAGE_SIZE || data_size > MESSAGE_MAX_MESSAGE_SIZE - meta_size)
        return fail("message_size exceeds limit");
    if (meta_size + data_size != message_size)
        return fail("size mismatch");
    return true;
}

}
} // export
