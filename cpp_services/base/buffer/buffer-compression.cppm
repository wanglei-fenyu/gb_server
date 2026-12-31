// ============================================================================
// gb.base.buffer : compression — 压缩类型、压缩流接口与块压缩基类
// ============================================================================
module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

export module gb.base.buffer : compression;
import gb.base.define;
import gb.base.misc;
export {
enum CompressType : int8_t
{
    CompressTypeNone = 0,
    CompressTypeGzip = 1,
    CompressTypeZlib = 2,
    CompressTypeLZ4  = 3,
};

namespace gb
{
/// 解压/压缩失败原因。None 表示成功；其余取值在流池层统一映射为拒绝，
/// 调用方不得把“出错后不再产出”与“正常读到末尾”混为一谈。
enum class CompressionError
{
    None = 0,
    InvalidArgument,
    Truncated,
    InvalidData,
    LimitExceeded,
    OutputError,
    NoMemory,
    Unsupported,
};

/// 单个压缩包解压后的输出上限（与网络帧 16MiB 上限一致），防解压炸弹。
inline constexpr size_t kMaxDecompressedBytes = 16 * 1024 * 1024;

/// 线协议允许的压缩类型（0..3）；非法值在入站校验时直接丢弃。
inline bool IsSupportedCompressType(int8_t type)
{
    return type == CompressTypeNone || type == CompressTypeGzip ||
           type == CompressTypeZlib || type == CompressTypeLZ4;
}

class AbstractCompressedOutputStream : public google::protobuf::io::ZeroCopyOutputStream
{
public:
    /// 将已写入的数据刷新到底层流并结束当前压缩块/流，之后可继续写下一段。
    virtual bool Flush() = 0;
    /// 写出全部剩余数据并完成压缩流（gzip/zlib 会写 trailer）。
    virtual bool Close() = 0;
    /// 最近一次失败原因；None 表示成功。
    virtual CompressionError Error() const = 0;
};

class AbstractCompressedInputStream : public google::protobuf::io::ZeroCopyInputStream
{
public:
    // 如果没有更多数据需要压缩，返回 true
    virtual bool ExpectAtEnd() = 0;
    // false 表示损坏、截断、超限或底层 I/O 失败；不能与正常 EOF 混用。
    virtual CompressionError Error() const = 0;
};

// level 对应 zlib 压缩等级
AbstractCompressedOutputStream * get_compressed_output_stream(google::protobuf::io::ZeroCopyOutputStream * ostream, CompressType type, int level=1);
AbstractCompressedInputStream * get_compressed_input_stream(google::protobuf::io::ZeroCopyInputStream * istream, CompressType type, size_t max_output_bytes = kMaxDecompressedBytes);

/// 完整验证一帧：拒绝截断、尾随数据、块/解压输出超过声明上限及非法压缩格式。
/// 成功时只返回验证过的载荷；失败时不向调用方交付部分解码结果。
CompressionError DecodeCompressedPayload(
    CompressType type,
    const char* compressed,
    size_t compressed_size,
    size_t max_output_bytes,
    std::string& output);
}


using google::protobuf::io::ZeroCopyInputStream;
using google::protobuf::io::ZeroCopyOutputStream;

using google::protobuf::io::CodedInputStream;
using google::protobuf::io::CodedOutputStream;


namespace gb
{
inline constexpr size_t BLOCKSIZE = 64 * 1024;

/// 块压缩流：每个块以 varint32(compressed_size) 开头，后接压缩数据。
/// 块解压后的原始数据不超过 BLOCKSIZE，整个流累计输出不超过 max_output_bytes。
/// 读端按 ZeroCopyInputStream 约定逐块交付数据，错误直接反映在 Error()，
/// 并且出错后不再交付任何数据（不得把负长度/部分解压结果交给上层）。
class BlockCompressionInputStream : public AbstractCompressedInputStream
{
public:
    explicit BlockCompressionInputStream(ZeroCopyInputStream* sub_stream, size_t max_output_bytes = kMaxDecompressedBytes);
    ~BlockCompressionInputStream() override;

    bool Next(const void** data, int* size) override;
    void BackUp(int count) override;
    bool Skip(int count) override;
    int64_t ByteCount() const override { return _byte_count; }
    bool ExpectAtEnd() override;
    CompressionError Error() const override { return _error; }

    /// 单个压缩块的最大压缩后长度（LZ4 最坏情况 64KiB 输入约 65.8KiB，留出余量）。
    static constexpr size_t kMaxCompressedBlockBytes = 128 * 1024;

protected:
    /// 解压一个块：input 为压缩数据，output 容量为 output_capacity。
    /// 成功返回 None 并写出实际解压字节数（1..output_capacity）；
    /// 数据非法/超限返回对应错误，不得写出超出 output_capacity 的数据。
    virtual CompressionError RawUncompress(const char* input,
                                           size_t compressed_size,
                                           char* output,
                                           size_t output_capacity,
                                           size_t& output_size) = 0;

private:
    bool LoadNextBlock();
    bool FetchRaw();
    void ReleaseRaw();
    /// 读 varint32：1 成功，0 在块边界正常结束，-1 截断/非法。
    int ReadVarint32(uint32_t& out);

    ZeroCopyInputStream* _raw_stream{nullptr};
    const char* _raw_ptr{nullptr};
    size_t _raw_avail{0};
    std::unique_ptr<char[]> _compressed_buffer;
    std::unique_ptr<char[]> _output_buffer;
    size_t _output_buffer_size{0};
    size_t _pos{0};
    size_t _last_size{0};
    size_t _max_output_bytes{0};
    size_t _byte_count{0};
    size_t _total_output{0};
    bool _eof{false};
    CompressionError _error{CompressionError::None};

    BlockCompressionInputStream(const BlockCompressionInputStream&) = delete;
    BlockCompressionInputStream& operator=(const BlockCompressionInputStream&) = delete;
};


class BlockCompressionOutputStream : public AbstractCompressedOutputStream {
public:
    explicit BlockCompressionOutputStream(ZeroCopyOutputStream* sub_stream);
    ~BlockCompressionOutputStream() override;

    bool Next(void** data, int* size) override;
    void BackUp(int count) override;
    int64_t ByteCount() const override { return _byte_count; }

    bool Flush() override;
    bool Close() override;
    CompressionError Error() const override { return _error; }

    static constexpr size_t kBlockSize = BLOCKSIZE;
    static constexpr size_t kMaxCompressedBlockBytes = BlockCompressionInputStream::kMaxCompressedBlockBytes;

protected:
    /// 压缩一个非空块：返回压缩后字节数（>0 且 <= output_capacity），失败返回负数。
    virtual int RawCompress(const char* input_buffer, size_t input_size,
                            char* output_buffer, size_t output_capacity) = 0;

private:
    bool EmitBlock();
    bool AppendRaw(const void* data, size_t size);

    ZeroCopyOutputStream* _sub_stream{nullptr};
    std::unique_ptr<char[]> _input_buffer;
    std::unique_ptr<char[]> _output_buffer;
    size_t _input_size{0};
    size_t _backed_up{0};
    size_t _byte_count{0};
    bool _closed{false};
    CompressionError _error{CompressionError::None};

    BlockCompressionOutputStream(const BlockCompressionOutputStream&) = delete;
    BlockCompressionOutputStream& operator=(const BlockCompressionOutputStream&) = delete;
};
} // namespace gb
} // export
