module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.buffer;
import gb.base.log.net;

// GzipInputStream / GzipOutputStream 基于 zlib 的 ZeroCopy 流封装。
// 设计要点：
//   - 输入流：zlib 错误（Z_DATA_ERROR 等）与“输入提前结束”（截断）绝不当作正常 EOF；
//     累计输出上限跨 gzip 拼接 member 生效；Skip/BackUp 有边界保护。
//   - 输出流：Close() 写出完整 trailer；Flush() 只刷新当前缓冲；任何失败记录在 Error()。

namespace gb {

static const int kDefaultBufferSize = 65536;

// ============================================================================
// GzipInputStream
// ============================================================================

GzipInputStream::GzipInputStream(
    ZeroCopyInputStream* sub_stream, Format format, int buffer_size, size_t max_output_bytes)
    : format_(format)
    , max_output_bytes_(max_output_bytes)
    , sub_stream_(sub_stream)
    , zerror_(Z_OK)
    , output_buffer_(nullptr)
    , output_buffer_length_(0)
{
    std::memset(&zcontext_, 0, sizeof(zcontext_));
    output_buffer_length_ = (buffer_size == -1) ? static_cast<size_t>(kDefaultBufferSize)
                                                : static_cast<size_t>(buffer_size);
    if (output_buffer_length_ == 0)
        output_buffer_length_ = kDefaultBufferSize;
    output_buffer_ = ::operator new(output_buffer_length_);
}

GzipInputStream::~GzipInputStream()
{
    if (initialized_)
    {
        // 未消费的底层输入归还给上层流（嵌套流时由上层决定后续如何读取）。
        if (zcontext_.avail_in > 0 && sub_stream_)
        {
            sub_stream_->BackUp(static_cast<int>(zcontext_.avail_in));
            zcontext_.avail_in = 0;
        }
        inflateEnd(&zcontext_);
        initialized_ = false;
    }
    ::operator delete(output_buffer_);
    output_buffer_ = nullptr;
}

bool GzipInputStream::FetchInput()
{
    if (!sub_stream_)
        return false;
    const void* in = nullptr;
    int         in_size = 0;
    if (!sub_stream_->Next(&in, &in_size) || in == nullptr || in_size <= 0)
        return false;
    zcontext_.next_in = static_cast<Bytef*>(const_cast<void*>(in));
    zcontext_.avail_in = static_cast<uInt>(in_size);
    return true;
}

bool GzipInputStream::Next(const void** data, int* size)
{
    if (data == nullptr || size == nullptr)
    {
        error_ = CompressionError::InvalidArgument;
        return false;
    }
    if (error_ != CompressionError::None)
        return false;

    for (;;)
    {
        if (consumed_ < produced_)
        {
            const size_t n = produced_ - consumed_;
            *data = static_cast<const char*>(output_buffer_) + consumed_;
            *size = static_cast<int>(n);
            consumed_ = produced_;
            last_size_ = n;
            byte_count_ += n;
            return true;
        }
        if (eof_)
            return false;

        if (member_finished_)
        {
            // 当前 gzip/zlib member 已完整结束：后面若是新 member 则继续，
            // 没有更多输入则正常结束；若后面是垃圾数据，inflate 会报 Z_DATA_ERROR。
            if (zcontext_.avail_in == 0 && !FetchInput())
            {
                eof_ = true;
                return false;
            }
            const int rc = inflateReset(&zcontext_);
            if (rc != Z_OK)
            {
                error_ = CompressionError::InvalidData;
                return false;
            }
            member_finished_ = false;
            continue;
        }

        if (!initialized_)
        {
            if (zcontext_.avail_in == 0 && !FetchInput())
            {
                // 完全没有压缩数据：gzip/zlib 合法流至少包含头与尾，视为截断。
                error_ = CompressionError::Truncated;
                return false;
            }
            int window_bits = 15;
            if (format_ == GZIP)
                window_bits += 16;
            else if (format_ == AUTO)
                window_bits += 32;
            zerror_ = inflateInit2(&zcontext_, window_bits);
            if (zerror_ != Z_OK)
            {
                error_ = CompressionError::InvalidData;
                return false;
            }
            initialized_ = true;
        }
        else if (zcontext_.avail_in == 0)
        {
            if (!FetchInput())
            {
                // 输入耗尽但还没看到流结束标记：截断，绝不当正常 EOF。
                error_ = CompressionError::Truncated;
                return false;
            }
        }

        zcontext_.next_out = static_cast<Bytef*>(output_buffer_);
        zcontext_.avail_out = static_cast<uInt>(output_buffer_length_);
        zerror_ = inflate(&zcontext_, Z_NO_FLUSH);
        const size_t produced = output_buffer_length_ - zcontext_.avail_out;

        if (produced > 0)
        {
            produced_ = produced;
            consumed_ = 0;
            last_size_ = 0;
            total_output_ += produced;
            if (max_output_bytes_ > 0 && total_output_ > max_output_bytes_)
            {
                limit_exceeded_ = true;
                error_ = CompressionError::LimitExceeded;
                produced_ = consumed_ = 0;
                return false;
            }
            // 本批输出正好是流的结尾时，标记 member 已结束：
            // 下一次 Next 交付完本批后可直接判断 EOF，而不是误报截断。
            if (zerror_ == Z_STREAM_END)
                member_finished_ = true;
            continue; // 交给下一次循环交付
        }

        if (zerror_ == Z_STREAM_END)
        {
            member_finished_ = true;
            continue;
        }
        if (zerror_ == Z_BUF_ERROR)
        {
            // 通常表示需要更多输入；回到循环头部补充输入。
            if (zcontext_.avail_in == 0)
                continue;
            // 有输入却既无产出也无进展：防止死循环，按损坏处理。
            error_ = CompressionError::InvalidData;
            return false;
        }
        if (zerror_ != Z_OK)
        {
            error_ = CompressionError::InvalidData;
            return false;
        }
        // Z_OK 且无产出：若还有输入且还有输出空间却无进展，视为损坏，避免死循环。
        if (zcontext_.avail_in > 0 && zcontext_.avail_out > 0)
        {
            error_ = CompressionError::InvalidData;
            return false;
        }
    }
}

bool GzipInputStream::ExpectAtEnd()
{
    if (error_ != CompressionError::None)
        return false;
    if (consumed_ < produced_)
        return false;
    const void* data = nullptr;
    int         size = 0;
    if (!Next(&data, &size))
        return error_ == CompressionError::None && eof_;
    BackUp(size);
    return false;
}

void GzipInputStream::BackUp(int count)
{
    if (count <= 0)
        return;
    if (static_cast<size_t>(count) > last_size_)
    {
        netlog::error("GzipInputStream::BackUp out of range count={} last={}", count, last_size_);
        return;
    }
    consumed_ -= static_cast<size_t>(count);
    last_size_ -= static_cast<size_t>(count);
    byte_count_ -= static_cast<size_t>(count);
}

bool GzipInputStream::Skip(int count)
{
    if (count < 0)
    {
        error_ = CompressionError::InvalidArgument;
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

int64 GzipInputStream::ByteCount() const
{
    return static_cast<int64>(byte_count_);
}

// ============================================================================
// GzipOutputStream
// ============================================================================

GzipOutputStream::Options::Options()
    : format(GZIP)
    , buffer_size(kDefaultBufferSize)
    , compression_level(Z_DEFAULT_COMPRESSION)
    , compression_strategy(Z_DEFAULT_STRATEGY)
{
}

GzipOutputStream::GzipOutputStream(ZeroCopyOutputStream* sub_stream)
{
    Init(sub_stream, Options());
}

GzipOutputStream::GzipOutputStream(ZeroCopyOutputStream* sub_stream, const Options& options)
{
    Init(sub_stream, options);
}

GzipOutputStream::GzipOutputStream(ZeroCopyOutputStream* sub_stream, Format format, int buffer_size)
{
    Options options;
    options.format = format;
    if (buffer_size != -1)
        options.buffer_size = buffer_size;
    Init(sub_stream, options);
}

void GzipOutputStream::Init(ZeroCopyOutputStream* sub_stream, const Options& options)
{
    sub_stream_ = sub_stream;
    options_ = options;
    std::memset(&zcontext_, 0, sizeof(zcontext_));
    buffer_size_ = options.buffer_size > 0 ? static_cast<size_t>(options.buffer_size)
                                           : static_cast<size_t>(kDefaultBufferSize);
    input_buffer_ = std::make_unique<char[]>(buffer_size_);

    const int window_bits_format = (options.format == ZLIB) ? 0 : 16;
    zerror_ = deflateInit2(&zcontext_,
                           options.compression_level,
                           Z_DEFLATED,
                           15 | window_bits_format,
                           8,
                           options.compression_strategy);
    initialized_ = (zerror_ == Z_OK);
    if (!initialized_)
        error_ = CompressionError::InvalidData;
}

GzipOutputStream::~GzipOutputStream()
{
    if (initialized_ && !closed_)
    {
        // 调用方未 Close 就销毁：尽力完成压缩流，避免生成截断的 gzip 数据。
        Close();
    }
    if (initialized_)
    {
        deflateEnd(&zcontext_);
        initialized_ = false;
    }
}

bool GzipOutputStream::DeflatePending(int flush)
{
    if (error_ != CompressionError::None)
        return false;
    if (!initialized_)
    {
        error_ = CompressionError::InvalidData;
        return false;
    }
    zcontext_.next_in = reinterpret_cast<Bytef*>(input_buffer_.get());
    zcontext_.avail_in = static_cast<uInt>(pending_ - backed_up_);

    for (;;)
    {
        if (!sub_stream_)
        {
            error_ = CompressionError::OutputError;
            return false;
        }
        void* out = nullptr;
        int   n = 0;
        if (!sub_stream_->Next(&out, &n) || out == nullptr || n <= 0)
        {
            error_ = CompressionError::OutputError;
            return false;
        }
        zcontext_.next_out = static_cast<Bytef*>(out);
        zcontext_.avail_out = static_cast<uInt>(n);
        const int rc = deflate(&zcontext_, flush);
        zerror_ = rc;
        const uInt left = zcontext_.avail_out;
        if (left > 0)
            sub_stream_->BackUp(static_cast<int>(left));

        if (rc == Z_STREAM_END)
            break;
        if (rc != Z_OK && rc != Z_BUF_ERROR)
        {
            error_ = CompressionError::InvalidData;
            return false;
        }
        if (flush == Z_FINISH)
        {
            // Z_FINISH 尚未收尾（输出空间已满）：继续下一块输出。
            if (rc == Z_BUF_ERROR)
            {
                error_ = CompressionError::InvalidData;
                return false;
            }
            continue;
        }
        if (flush == Z_NO_FLUSH)
        {
            if (zcontext_.avail_in == 0)
                break;
            continue; // 输出空间不足，继续压缩剩余输入
        }
        // Z_SYNC_FLUSH / Z_FULL_FLUSH：输出空间还有剩余且返回 Z_OK 表示刷新完成。
        if (left > 0)
            break;
    }

    pending_ = 0;
    backed_up_ = 0;
    return true;
}

bool GzipOutputStream::Next(void** data, int* size)
{
    if (data == nullptr || size == nullptr)
    {
        error_ = CompressionError::InvalidArgument;
        return false;
    }
    if (error_ != CompressionError::None || closed_)
        return false;
    if (pending_ > 0)
    {
        if (!DeflatePending(Z_NO_FLUSH))
            return false;
    }
    *data = input_buffer_.get();
    *size = static_cast<int>(buffer_size_);
    pending_ = buffer_size_;
    backed_up_ = 0;
    byte_count_ += buffer_size_;
    return true;
}

void GzipOutputStream::BackUp(int count)
{
    if (count <= 0)
        return;
    if (static_cast<size_t>(count) > pending_ - backed_up_)
    {
        netlog::error("GzipOutputStream::BackUp out of range count={} pending={}", count, pending_ - backed_up_);
        return;
    }
    backed_up_ += static_cast<size_t>(count);
    byte_count_ -= static_cast<size_t>(count);
}

int64 GzipOutputStream::ByteCount() const
{
    return static_cast<int64>(byte_count_);
}

bool GzipOutputStream::Flush()
{
    if (error_ != CompressionError::None)
        return false;
    if (closed_)
        return true;
    return DeflatePending(Z_SYNC_FLUSH);
}

bool GzipOutputStream::Close()
{
    if (closed_)
        return error_ == CompressionError::None;
    closed_ = true;
    if (error_ != CompressionError::None)
        return false;
    if (!DeflatePending(Z_FINISH))
        return false;
    if (initialized_)
    {
        const int rc = deflateEnd(&zcontext_);
        initialized_ = false;
        if (rc != Z_OK)
        {
            error_ = CompressionError::InvalidData;
            return false;
        }
    }
    zerror_ = Z_STREAM_END;
    return true;
}

} // namespace gb
