// ============================================================================
// gb.base.msgpack : types — 错误码、错误类别、error_code 与 format_t
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <system_error>

export module gb.base.msgpack : types;
export {
namespace gb::msgpack
{
class Packer;
class Unpacker;

enum class UnPackErrorType
{
    eNone = 0,
    eOutRange = 1,
};

struct MsgPackBase
{
    virtual void pack(Packer &packer) = 0;
    virtual void unpack(Unpacker &unpacker) = 0;
};

struct UnpackerErrorCategory : public std::error_category
{
    const char *name() const noexcept override
    {
        return "MsgUnpacker";
    }

    std::string message(int ec) const override
    {
        switch (static_cast<UnPackErrorType>(ec))
        {
        case UnPackErrorType::eOutRange:
            return "unpack out range";
        default:
            return "unpack other error";
        }
    }
};

/// 错误类别单例：用函数内静态而不是 inline 变量。
/// （clang 在模块分片里会给 inline 变量生成 .init_array → .text.startup 引用，
///  该 COMDAT 段被链接器丢弃后会报 `defined in discarded section`。）
inline const UnpackerErrorCategory &unpacker_error_category() noexcept
{
    static const UnpackerErrorCategory category;
    return category;
}

inline std::error_code make_error_code(UnPackErrorType error_type)
{
    std::error_code ec(static_cast<int>(error_type), unpacker_error_category());
    return ec;
}

}

namespace gb::msgpack {enum class format_t : uint8_t
{
    nil = 0xc0,
    false_bool = 0xc2,
    true_bool = 0xc3,
    bin8 = 0xc4,
    bin16 = 0xc5,
    bin32 = 0xc6,
    ext8 = 0xc7,
    ext16 = 0xc8,
    ext32 = 0xc9,
    float32 = 0xca,
    float64 = 0xcb,
    uint8 = 0xcc,
    uint16 = 0xcd,
    uint32 = 0xce,
    uint64 = 0xcf,
    int8 = 0xd0,
    int16 = 0xd1,
    int32 = 0xd2,
    int64 = 0xd3,
    fixext1 = 0xd4,
    fixext2 = 0xd5,
    fixext4 = 0xd6,
    fixext8 = 0xd7,
    fixext16 = 0xd8,
    str8 = 0xd9,
    str16 = 0xda,
    str32 = 0xdb,
    array16 = 0xdc,
    array32 = 0xdd,
    map16 = 0xde,
    map32 = 0xdf,
    table = 0xe0
};
}
} // export
