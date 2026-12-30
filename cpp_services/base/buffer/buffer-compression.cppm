// ============================================================================
// gb.base.buffer : compression — 压缩类型、压缩流接口与块压缩基类
// ============================================================================
module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <cstddef>
#include <cstdint>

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
    virtual bool Flush() = 0;
    virtual bool Close() = 0;

};

class AbstractCompressedInputStream : public google::protobuf::io::ZeroCopyInputStream
{
public:
    // 如果没有更多数据需要压缩，返回 true
    virtual bool ExpectAtEnd() = 0;
};

// level 对应 zlib 压缩等级
AbstractCompressedOutputStream * get_compressed_output_stream(google::protobuf::io::ZeroCopyOutputStream * ostream, CompressType type, int level=1);
AbstractCompressedInputStream * get_compressed_input_stream(google::protobuf::io::ZeroCopyInputStream * istream, CompressType type, size_t max_output_bytes = kMaxDecompressedBytes);
}


using google::protobuf::io::ZeroCopyInputStream;
using google::protobuf::io::ZeroCopyOutputStream;

using google::protobuf::io::CodedInputStream;
using google::protobuf::io::CodedOutputStream;


namespace gb
{
inline constexpr size_t BLOCKSIZE = 64 * 1024;
class BlockCompressionInputStream : public AbstractCompressedInputStream
{
public:
    explicit BlockCompressionInputStream(ZeroCopyInputStream* sub_stream, size_t max_output_bytes = kMaxDecompressedBytes);
    virtual ~BlockCompressionInputStream();


    bool Next(const void** data, int* size);
    void BackUp(int count);
    bool Skip(int count);
    int64_t ByteCount() const { return _byte_count; }
    bool ExpectAtEnd() { return true; }
 protected:
    virtual void RawUncompress(char* input_buffer, uint32_t compressed_size) = 0;
  
    char* _output_buffer;
    size_t _output_buffer_size;
    size_t _output_buffer_capacity;
    size_t _max_output_bytes;

private:
    void reset_input_stream();
private:

    CodedInputStream* _sub_stream;
    ZeroCopyInputStream* _raw_stream;

    int _backed_up_bytes;
    size_t _byte_count;

    BlockCompressionInputStream(const BlockCompressionInputStream&) = delete;
    BlockCompressionInputStream& operator=(const BlockCompressionInputStream&) = delete;
};


class BlockCompressionOutputStream : public AbstractCompressedOutputStream {
 public:
    explicit BlockCompressionOutputStream(ZeroCopyOutputStream* sub_stream);
    virtual ~BlockCompressionOutputStream();
    
    bool Next(void** data, int* size);
    void BackUp(int count);
    int64_t ByteCount() const { return _byte_count; };

    bool Flush();
    bool Close() { return Flush(); }

 protected:
    virtual uint32_t MaxCompressedLength(size_t input_size) = 0;
    virtual uint32_t RawCompress(char* input_buffer, size_t input_size, char* output_buffer) = 0;
    char* _input_buffer;
   
 private:
    CodedOutputStream* _sub_stream;
  
    int _backed_up_bytes;
    size_t _byte_count;

    BlockCompressionOutputStream(const BlockCompressionOutputStream&) = delete;
    BlockCompressionOutputStream& operator=(const BlockCompressionOutputStream&) = delete;
};
} // namespace gb
} // export
