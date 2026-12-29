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
            netlog::check((false), "false");
            return nullptr;
    }
}

AbstractCompressedInputStream* get_compressed_input_stream(google::protobuf::io::ZeroCopyInputStream* istream, CompressType type)
{
    switch (type)
    {
        case CompressTypeGzip:
            return new GzipInputStream(istream, GzipInputStream::GZIP);
            break;
        case CompressTypeZlib:
            return new GzipInputStream(istream, GzipInputStream::ZLIB);
            break;
        case CompressTypeLZ4:
            return new LZ4InputStream(istream);
            break;
        default:
            netlog::check((false), "false");
            return nullptr;
    }
}

}
