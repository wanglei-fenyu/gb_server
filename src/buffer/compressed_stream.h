#pragma once 
#include <google/protobuf/io/zero_copy_stream.h>
#include "define/def.h"
#include "define/define.h"
#include "compressed_def.h"
namespace gb
{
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
AbstractCompressedInputStream * get_compressed_input_stream(google::protobuf::io::ZeroCopyInputStream * istream, CompressType type);
}
