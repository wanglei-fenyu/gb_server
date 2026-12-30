module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/message.h>
#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.buffer;
import gb.base.log.net;

namespace gb
{

AbstractCompressedOutputStream* get_compressed_output_stream(google::protobuf::io::ZeroCopyOutputStream* ostream, CompressType type, int level /*=1*/)
{
    switch (type)
    {
        case CompressTypeGzip:
            {
                GzipOutputStream::Options o;
                o.format = GzipOutputStream::GZIP;
                o.compression_level = level;
                return new GzipOutputStream(ostream, o);
            }
            break;
        case CompressTypeZlib:
             {
                GzipOutputStream::Options o;
                o.format = GzipOutputStream::ZLIB;
                o.compression_level = level;
                return new GzipOutputStream(ostream, o);
            }
            break;
        case CompressTypeLZ4:
            return new LZ4OutputStream(ostream);
            break;
        default:
            // 非法压缩类型返回空指针（不再 CHECK 崩溃）；入站 Meta 已在分发前校验
            return nullptr;
    }
}

AbstractCompressedInputStream* get_compressed_input_stream(google::protobuf::io::ZeroCopyInputStream* istream, CompressType type, size_t max_output_bytes)
{
    switch (type)
    {
        case CompressTypeGzip:
            return new GzipInputStream(istream, GzipInputStream::GZIP, -1, max_output_bytes);
            break;
        case CompressTypeZlib:
            return new GzipInputStream(istream, GzipInputStream::ZLIB, -1, max_output_bytes);
            break;
        case CompressTypeLZ4:
            return new LZ4InputStream(istream, max_output_bytes);
            break;
        default:
            // 非法压缩类型返回空指针；调用方必须判空
            return nullptr;
    }
}

}
