module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.buffer;
import gb.base.define;
import gb.base.log.net;

namespace gb
{

namespace
{
constexpr int kMaxVarint32Bytes = 5;

size_t EncodeVarint32(uint32_t value, char* out)
{
    size_t n = 0;
    while (value >= 0x80)
    {
        out[n++] = static_cast<char>((value & 0x7F) | 0x80);
        value >>= 7;
    }
    out[n++] = static_cast<char>(value);
    return n;
}
} // namespace

// ============================================================================
// BlockCompressionInputStream
// ============================================================================

BlockCompressionInputStream::BlockCompressionInputStream(ZeroCopyInputStream* sub_stream, size_t max_output_bytes)
    : _raw_stream(sub_stream)
    , _max_output_bytes(max_output_bytes)
{
    _output_buffer = std::make_unique<char[]>(BLOCKSIZE);
    _compressed_buffer = std::make_unique<char[]>(kMaxCompressedBlockBytes);
}

BlockCompressionInputStream::~BlockCompressionInputStream()
{
    // 交还尚未消费的底层字节（嵌套流时允许读取方继续读取其后的数据）。
    ReleaseRaw();
}

bool BlockCompressionInputStream::FetchRaw()
{
    if (!_raw_stream)
        return false;
    const void* data = nullptr;
    int         size = 0;
    if (!_raw_stream->Next(&data, &size) || data == nullptr || size <= 0)
        return false;
    _raw_ptr = static_cast<const char*>(data);
    _raw_avail = static_cast<size_t>(size);
    return true;
}

void BlockCompressionInputStream::ReleaseRaw()
{
    if (_raw_avail > 0 && _raw_stream)
    {
        _raw_stream->BackUp(static_cast<int>(_raw_avail));
        _raw_avail = 0;
    }
    _raw_ptr = nullptr;
}

int BlockCompressionInputStream::ReadVarint32(uint32_t& out)
{
    out = 0;
    for (int shift = 0; shift < kMaxVarint32Bytes * 7; shift += 7)
    {
        if (_raw_avail == 0 && !FetchRaw())
            return shift == 0 ? 0 : -1; // 0：块边界处正常结束；-1：varint 中途截断
        const uint8_t byte = static_cast<uint8_t>(*_raw_ptr++);
        --_raw_avail;
        if (shift == 28 && (byte & 0xF0u) != 0)
            return -1; // 超过 32 位
        out |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0)
            return 1;
    }
    return -1;
}

bool BlockCompressionInputStream::LoadNextBlock()
{
    for (;;)
    {
        uint32_t compressed_size = 0;
        const int rc = ReadVarint32(compressed_size);
        if (rc == 0)
        {
            _eof = true;
            return false;
        }
        if (rc < 0)
        {
            _error = CompressionError::Truncated;
            return false;
        }
        if (compressed_size == 0)
        {
            _error = CompressionError::InvalidData;
            return false;
        }
        if (compressed_size > kMaxCompressedBlockBytes)
        {
            _error = CompressionError::LimitExceeded;
            return false;
        }
        // 读取完整压缩块：跨底层读边界拼接，读取不足一律按截断拒绝。
        size_t got = 0;
        while (got < compressed_size)
        {
            if (_raw_avail == 0 && !FetchRaw())
            {
                _error = CompressionError::Truncated;
                return false;
            }
            const size_t take = std::min(_raw_avail, static_cast<size_t>(compressed_size) - got);
            std::memcpy(_compressed_buffer.get() + got, _raw_ptr, take);
            _raw_ptr += take;
            _raw_avail -= take;
            got += take;
        }

        size_t capacity = BLOCKSIZE;
        bool   capacity_clamped = false;
        if (_max_output_bytes > 0)
        {
            if (_total_output >= _max_output_bytes)
            {
                _error = CompressionError::LimitExceeded;
                return false;
            }
            if (_max_output_bytes - _total_output < capacity)
            {
                capacity = _max_output_bytes - _total_output;
                capacity_clamped = true;
            }
        }

        size_t produced = 0;
        const CompressionError err = RawUncompress(_compressed_buffer.get(), compressed_size,
                                                   _output_buffer.get(), capacity, produced);
        if (err != CompressionError::None)
        {
            // LZ4 的“输出装不下”和“数据损坏”都表现为解压失败。容量是被剩余输出上限
            // 钳制住时，用完整块容量再试一次以区分“超限”与“损坏”，只在失败路径付出成本。
            if (capacity_clamped)
            {
                size_t full_size = 0;
                if (RawUncompress(_compressed_buffer.get(), compressed_size,
                                  _output_buffer.get(), BLOCKSIZE, full_size) == CompressionError::None &&
                    full_size > 0)
                {
                    _error = CompressionError::LimitExceeded;
                    return false;
                }
            }
            _error = err;
            return false;
        }
        if (produced == 0 || produced > capacity || produced > BLOCKSIZE)
        {
            _error = CompressionError::InvalidData;
            return false;
        }
        _total_output += produced;
        _output_buffer_size = produced;
        _pos = 0;
        _last_size = 0;
        return true;
    }
}

bool BlockCompressionInputStream::Next(const void** data, int* size)
{
    if (_error != CompressionError::None)
        return false;
    if (data == nullptr || size == nullptr)
    {
        _error = CompressionError::InvalidArgument;
        return false;
    }
    if (_pos >= _output_buffer_size)
    {
        if (!LoadNextBlock())
            return false;
    }
    const size_t n = _output_buffer_size - _pos;
    *data = _output_buffer.get() + _pos;
    *size = static_cast<int>(n);
    _pos = _output_buffer_size;
    _last_size = n;
    _byte_count += n;
    return true;
}

void BlockCompressionInputStream::BackUp(int count)
{
    if (count <= 0)
        return;
    if (static_cast<size_t>(count) > _last_size)
    {
        // 回退超过上一次交付范围说明调用方破坏了流契约；拒绝回退并保留原位置。
        netlog::error("BlockCompressionInputStream::BackUp out of range count={} last={}", count, _last_size);
        return;
    }
    _pos -= static_cast<size_t>(count);
    _last_size -= static_cast<size_t>(count);
    _byte_count -= static_cast<size_t>(count);
}

bool BlockCompressionInputStream::Skip(int count)
{
    if (count < 0)
    {
        _error = CompressionError::InvalidArgument;
        return false;
    }
    while (count > 0)
    {
        const void* data = nullptr;
        int         size = 0;
        if (!Next(&data, &size))
            return false;
        if (size > count)
        {
            BackUp(size - count);
            return true;
        }
        count -= size;
    }
    return true;
}

bool BlockCompressionInputStream::ExpectAtEnd()
{
    if (_error != CompressionError::None)
        return false;
    if (_pos < _output_buffer_size)
        return false; // 当前块还有未读数据
    if (_eof)
        return true;
    if (_raw_avail > 0)
        return false; // 底层还有未解析数据（可能是下一块或尾随垃圾）
    if (!FetchRaw())
    {
        _eof = true;
        return true;
    }
    _raw_stream->BackUp(static_cast<int>(_raw_avail));
    _raw_avail = 0;
    _raw_ptr = nullptr;
    return false;
}

// ============================================================================
// BlockCompressionOutputStream
// ============================================================================

BlockCompressionOutputStream::BlockCompressionOutputStream(ZeroCopyOutputStream* sub_stream)
    : _sub_stream(sub_stream)
{
    _input_buffer = std::make_unique<char[]>(kBlockSize);
    _output_buffer = std::make_unique<char[]>(kMaxCompressedBlockBytes);
}

BlockCompressionOutputStream::~BlockCompressionOutputStream()
{
    if (!_closed && _error == CompressionError::None && _input_size > 0)
    {
        // 调用方未 Close 就销毁：尽力写出已提交的数据块，失败也无法回报；
        // 正常路径始终显式 Close() 并检查 Error()。
        EmitBlock();
    }
}

bool BlockCompressionOutputStream::AppendRaw(const void* data, size_t size)
{
    const char* p = static_cast<const char*>(data);
    while (size > 0)
    {
        if (!_sub_stream)
        {
            _error = CompressionError::OutputError;
            return false;
        }
        void* out = nullptr;
        int   n = 0;
        if (!_sub_stream->Next(&out, &n) || out == nullptr || n <= 0)
        {
            _error = CompressionError::OutputError;
            return false;
        }
        const size_t take = std::min(size, static_cast<size_t>(n));
        std::memcpy(out, p, take);
        if (take < static_cast<size_t>(n))
            _sub_stream->BackUp(static_cast<int>(static_cast<size_t>(n) - take));
        p += take;
        size -= take;
    }
    return true;
}

bool BlockCompressionOutputStream::EmitBlock()
{
    if (_error != CompressionError::None)
        return false;
    const size_t used = _input_size - _backed_up;
    if (used == 0)
    {
        _input_size = 0;
        _backed_up = 0;
        return true;
    }
    const int compressed = RawCompress(_input_buffer.get(), used,
                                       _output_buffer.get(), kMaxCompressedBlockBytes);
    if (compressed <= 0 || static_cast<size_t>(compressed) > kMaxCompressedBlockBytes)
    {
        _error = CompressionError::InvalidData;
        return false;
    }
    char   header[kMaxVarint32Bytes];
    const size_t header_len = EncodeVarint32(static_cast<uint32_t>(compressed), header);
    if (!AppendRaw(header, header_len) || !AppendRaw(_output_buffer.get(), static_cast<size_t>(compressed)))
        return false;
    _input_size = 0;
    _backed_up = 0;
    return true;
}

bool BlockCompressionOutputStream::Next(void** data, int* size)
{
    if (data == nullptr || size == nullptr)
    {
        _error = CompressionError::InvalidArgument;
        return false;
    }
    if (_closed || _error != CompressionError::None)
        return false;
    if (_input_size > 0)
    {
        if (!EmitBlock())
            return false;
    }
    *data = _input_buffer.get();
    *size = static_cast<int>(kBlockSize);
    _input_size = kBlockSize;
    _backed_up = 0;
    _byte_count += kBlockSize;
    return true;
}

void BlockCompressionOutputStream::BackUp(int count)
{
    if (count <= 0)
        return;
    if (static_cast<size_t>(count) > _input_size - _backed_up)
    {
        netlog::error("BlockCompressionOutputStream::BackUp out of range count={} used={}",
                      count, _input_size - _backed_up);
        return;
    }
    _backed_up += static_cast<size_t>(count);
    _byte_count -= static_cast<size_t>(count);
}

bool BlockCompressionOutputStream::Flush()
{
    if (_error != CompressionError::None)
        return false;
    if (_closed)
        return true;
    return EmitBlock();
}

bool BlockCompressionOutputStream::Close()
{
    if (_closed)
        return _error == CompressionError::None;
    _closed = true;
    if (_error != CompressionError::None)
        return false;
    return EmitBlock();
}

// ============================================================================
// LZ4 块编解码
// ============================================================================

CompressionError LZ4InputStream::RawUncompress(const char* input, size_t compressed_size,
                                               char* output, size_t output_capacity,
                                               size_t& output_size)
{
    output_size = 0;
    if (input == nullptr || output == nullptr || compressed_size == 0 || output_capacity == 0)
        return CompressionError::InvalidArgument;
    if (compressed_size > static_cast<size_t>(INT_MAX) || output_capacity > static_cast<size_t>(INT_MAX))
        return CompressionError::LimitExceeded;
    const int produced = LZ4_uncompress_unknownOutputSize(
        input, output, static_cast<int>(compressed_size), static_cast<int>(output_capacity));
    if (produced <= 0)
        return CompressionError::InvalidData; // 负值为损坏位置，0 为无效空块
    if (static_cast<size_t>(produced) > output_capacity)
        return CompressionError::InvalidData;
    output_size = static_cast<size_t>(produced);
    return CompressionError::None;
}

int LZ4OutputStream::RawCompress(const char* input_buffer, size_t input_size,
                                char* output_buffer, size_t output_capacity)
{
    if (input_buffer == nullptr || output_buffer == nullptr || input_size == 0)
        return -1;
    if (input_size > static_cast<size_t>(INT_MAX) || output_capacity > static_cast<size_t>(INT_MAX))
        return -1;
    const int bound = LZ4_compressBound(static_cast<int>(input_size));
    if (bound <= 0 || static_cast<size_t>(bound) > output_capacity)
        return -1;
    return LZ4_compress(input_buffer, output_buffer, static_cast<int>(input_size));
}

} // namespace gb
