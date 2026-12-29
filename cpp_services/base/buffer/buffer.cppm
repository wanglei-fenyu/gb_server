// ============================================================================
// gb.base.buffer — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：buffer/compressed_def.h, buffer/buffer_handle.h, buffer/compressed_stream.h, buffer/tran_buf_pool.h, buffer/buffer.h, buffer/lz4.h, buffer/block_wrappers.h, buffer/gzip_stream.h
// ============================================================================
module;
#include <atomic>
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

export module gb.base.buffer;
export import gb.base.define;
export import gb.base.misc;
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


//buffer块
struct BufferHandle
{
    char* data; //数据首地址
    int   size; //数据大小

    union
    {
        int capacity; //WriteBuffer 使用，块的容量
        int offset;   //ReadBuffer 使用，块的起始位置
    };

    BufferHandle(char* _data, int _capacity) :
        data(_data), size(0), capacity(_capacity) {}

    BufferHandle(char* _data, int _size, int _offset) :
        data(_data), size(_size), offset(_offset) {}
};


} // namespace gb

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

namespace gb
{
// 基础块大小 = 64B；最大膨胀因子：64<<9 = 32K
inline constexpr unsigned kTranBufBlockBaseSize  = 64u;
inline constexpr unsigned kTranBufBlockMaxFactor = 9u;
} // namespace gb

/// <summary>
/// 线程安全的传输缓冲区内存池
/// 支持引用计数用于写时复制语义
/// int和atomic<int>大小相同
/// 块布局：BlockSize(int*1) + RefCount(atomic<int>) + Data
/// </summary>


namespace gb
{


class TranBufPool
{
public:
    inline static void* malloc(int factor = 0)
    {
        void* p = ::malloc(kTranBufBlockBaseSize << factor);
        if (p != nullptr)
        {
            *(reinterpret_cast<int*>(p)) = kTranBufBlockBaseSize << factor; // 在开头存储块大小
            //*(reinterpret_cast<int*>(p) + 1) = 1;                                      // 初始化引用计数为1
            auto refCount = reinterpret_cast<std::atomic<int>*>(p) + 1;
            *refCount     = 1;
            p             = reinterpret_cast<int*>(p) + 2; // 跳过两个int大小的字段，返回数据指针
        }
        return p;
    }


    inline static int block_size(void* p)
    {
        return *(reinterpret_cast<int*>(p) - 2);
    }

    inline static int capacity(void* p)
    {
        // 块开头的总大小 - 两个int大小的元数据字段
        return *(reinterpret_cast<int*>(p) - 2) - sizeof(int) * 2;
    }

    inline static void add_ref(void* p)
    {
        auto refCount = reinterpret_cast<std::atomic<int>*>(p) - 1;
        //refCount->fetch_add(1, std::memory_order_relaxed);
        atomic_inc(refCount);
    }

    inline static void free(void* p)
    {
        auto refCount = reinterpret_cast<std::atomic<int>*>(p) - 1;
        if (atomic_dec_ret_old(refCount) == 1)
        {
            ::free(reinterpret_cast<int*>(p) - 2);
        }
        //if (atomic_dec_ret_old(reinterpret_cast<int*>(p) - 1) == 1)
        //{
        //    ::free(reinterpret_cast<int*>(p) - 2);
        //}
    }
};

} // namespace gb

namespace gb
{


using BufferHandlePtr              = std::shared_ptr<BufferHandle>;
using BufHandleList                = std::deque<BufferHandle>;
using BufHandleListIterator        = std::deque<BufferHandle>::iterator;
using BufHandleListReverseIterator = std::deque<BufferHandle>::reverse_iterator;

class ReadBuffer : public google::protobuf::io::ZeroCopyInputStream
{
public:
    ReadBuffer();
    virtual ~ReadBuffer();

    /**
     * 向buffer中添加bufferHandle
     * 前提条件：
     *      1.之前没有调用过Next()、Backup()或Skip()方法
     *      2.buf_handle的大小应该大于0
     *      3.read_buffer不应该为NULL
     */
    void Append(const BufferHandle& buf_handle);
    void Append(const ReadBuffer* read_buffer);

    //获取缓冲区总的字节数
    int64_t TotalCount() const;

    //获取缓冲区占用块的个数
    int BlockCount() const;

    //获取缓冲区占用的总块大小。
    int64_t TotalBlockSize() const;

    std::string ToString();

    bool    Next(const void** data, int* size);
    void    BackUp(int count);
    bool    Skip(int count);
    int64_t ByteCount() const;

private:
    BufHandleList         _buf_list;
    int64_t               _total_block_size; //缓冲区总的块大小
    int64_t               _total_bytes;      //缓冲区总字节
    BufHandleListIterator _cur_it;           //当前节点
    int                   _cur_pos;
    int                   _last_bytes; //最后读取的字节数
    int64_t               _read_bytes; //总共读取的字节数

    ReadBuffer(const ReadBuffer&) = delete;
    ReadBuffer& operator=(const ReadBuffer&) = delete;
};


class WriteBuffer : public google::protobuf::io::ZeroCopyOutputStream
{
public:
    WriteBuffer();
    virtual ~WriteBuffer();


    int64_t TotalCapacity() const;

    int BlockCount() const;

    int64_t TotalBlockSize() const;


    /**
     * 从Writebuffer(输出流)取出数据，将其写入到ReadBuffer(输入流)
     * 执行完之后 WriteBuffer会被清空  就像一个全新的WriteBuffer
     */
    void SwapOut(ReadBuffer* is);

    /**
     * 在缓冲区中保留一些空间。
     * 成功，返回预留空间的头部位置。
     * 失败，返回-1。
     */
    int64_t Reserve(int count);

    void SetData(int64_t pos, const char* data, int size);

    bool    Next(void** data, int* size);
    void    BackUp(int count);
    int64_t ByteCount() const;

    bool Append(const std::string& data);
    bool Append(const char* data, int size);


    void set_base_block_factor(size_t factor);

    size_t base_block_factor();

private:
    // 在这个buffer结尾拓展一个新的内存块
    bool Extend();

private:
    BufHandleList _buf_list;
    int64_t       _total_block_size;  //缓冲区中的总块大小
    int64_t       _total_capacity;    //缓冲区中的总容量
    int           _last_bytes;        //最后写入的字节数
    int64_t       _write_bytes;       //总共写入的字节数
    size_t        _base_block_factor; //内存块膨胀因子

    WriteBuffer(const WriteBuffer&) = delete;
    WriteBuffer& operator=(const WriteBuffer&) = delete;
};

using ReadBufferPtr = std::shared_ptr<ReadBuffer>;
using WriteBufferPtr = std::shared_ptr<WriteBuffer>;

} // namespace gb

namespace gb {

//****************************
// 简单函数
//****************************

int LZ4_compress   (const char* source, char* dest, int isize);
int LZ4_uncompress (const char* source, char* dest, int osize);

/*
LZ4_compress()：
	isize  ：输入大小，最大支持约 1.9GB
	return ：写入 dest 缓冲区的字节数；
	         若压缩失败返回 0（设置了 LZ4_COMPRESSMIN 时）
	note   ：目标缓冲区必须已分配。
	         目标缓冲区必须按最坏情况（输入数据不可压缩）大小分配，
	         最坏情况大小由 LZ4_compressBound() 给出。

LZ4_uncompress()：
	osize  ：输出大小，即原始大小
	return ：从源缓冲区读取的字节数
	         若源数据流损坏，函数停止解码并返回负值，
	         指示出错指令的字节位置
	         本函数从不写超过 dest + osize，可防御恶意数据包
	note   ：目标缓冲区必须已分配
*/


//****************************
// 高级函数
//****************************

int LZ4_compressBound(int isize);

/*
LZ4_compressBound()：
	返回 LZ4 在"最坏情况"（输入数据不可压缩）下可能输出的最大大小，
	主要用于输出缓冲区内存分配。

	isize  ：输入大小，最大支持约 1.9GB
	return ："最坏情况"下的最大输出大小
	note   ：本函数受 "int" 范围限制（2^31-1）
*/


int LZ4_uncompress_unknownOutputSize (const char* source, char* dest, int isize, int maxOutputSize);

/*
LZ4_uncompress_unknownOutputSize()：
	isize  ：输入大小，即压缩后大小
	maxOutputSize ：目标缓冲区大小（必须已分配）
	return ：目标缓冲区中解码的字节数（必然 <= maxOutputSize）
	         若源数据流损坏，函数停止解码并返回负值，
	         指示出错指令的字节位置
	         本函数从不写超过 dest + maxOutputSize，可防御恶意数据包
	note   ：目标缓冲区必须已分配。
	         本版本比 LZ4_uncompress() 略慢
*/


int LZ4_compressCtx(void** ctx, const char* source,  char* dest, int isize);
int LZ4_compress64kCtx(void** ctx, const char* source,  char* dest, int isize);

/*
LZ4_compressCtx()：
	本函数显式管理 CTX 内存结构。
	避免每次调用时分配/释放内存，在频繁调用 malloc 时提高性能。
	仅当内存分配在堆上时有用（HASH_LOG 值超过 STACK_LIMIT）。
	性能差异仅在重复对许多小数据段调用压缩函数时明显。
	note：默认情况下内存分配在栈上，因此不会调用 "malloc"。
LZ4_compress64kCtx()：
	与 LZ4_compressCtx() 相同，但针对小输入（<64KB）优化。
	isize *必须* <64KB，否则输出将损坏。

	首次调用：传入 *ctx=NULL，会自动分配。
	后续调用：复用同一个 ctx 指针。
	多线程时请为不同线程使用不同指针。

*/

} // namespace gb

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
    explicit BlockCompressionInputStream(ZeroCopyInputStream* sub_stream);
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



class LZ4InputStream : public BlockCompressionInputStream {
 public:

  explicit LZ4InputStream(ZeroCopyInputStream* sub_stream) : BlockCompressionInputStream(sub_stream) {};
  
  virtual void RawUncompress(char* input_buffer, uint32_t compressed_size);
  
  LZ4InputStream(const LZ4InputStream&) = delete;
  LZ4InputStream& operator=(const LZ4InputStream&) = delete;
};

class LZ4OutputStream : public BlockCompressionOutputStream {
 public:
  explicit LZ4OutputStream(ZeroCopyOutputStream* sub_stream) : BlockCompressionOutputStream(sub_stream) {};
  
  virtual uint32_t MaxCompressedLength(size_t input_size);
  virtual uint32_t RawCompress(char* input_buffer, size_t input_size, char* output_buffer);
  
  LZ4OutputStream(const LZ4OutputStream&) = delete;
  LZ4OutputStream& operator=(const LZ4OutputStream&) = delete;
};

}

// Copyright (c) 2014 Baidu.com, Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// This file is modified from Protocal Buffers.
//
// Protocol Buffers - Google's data interchange format
// Copyright 2008 Google Inc.  All rights reserved.
// http://code.google.com/p/protobuf/
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
// copyright notice, this list of conditions and the following disclaimer
// in the documentation and/or other materials provided with the
// distribution.
//     * Neither the name of Google Inc. nor the names of its
// contributors may be used to endorse or promote products derived from
// this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// Author: brianolson@google.com (Brian Olson)
//
// 本文件包含 GzipInputStream 与 GzipOutputStream 类的定义。
//
// GzipInputStream 从底层的 ZeroCopyInputStream 解压数据，
// 并以 ZeroCopyInputStream 的形式提供解压后的数据。
//
// GzipOutputStream 是一个 ZeroCopyOutputStream，向底层的
// ZeroCopyOutputStream 压缩写入数据。
//
// Johannes Ebke 的修改：新增 ExpectAtEnd






namespace gb {

using google::protobuf::io::ZeroCopyOutputStream;
using google::protobuf::io::ZeroCopyInputStream;
typedef int64_t int64;

// 通过 zlib 读取压缩数据的 ZeroCopyInputStream
class GzipInputStream : public AbstractCompressedInputStream {

 public:
  // 构造函数使用的格式标识
  enum Format {
    // zlib 自动检测 gzip 头或 deflate 流
    AUTO = 0,

    // GZIP 流带有额外的文件属性头数据。
    GZIP = 1,

    // 更简单的 zlib 流格式。
    ZLIB = 2,
  };

  // buffer_size 和 format 可传 -1，表示使用默认的 64kB 缓冲和 GZIP 格式
  explicit GzipInputStream(
      ZeroCopyInputStream* sub_stream,
      Format format = AUTO,
      int buffer_size = -1);
  virtual ~GzipInputStream();

  // 返回最后一条错误信息，无错误时返回 NULL。
  inline const char* ZlibErrorMessage() const {
      return zcontext_.msg;
  }
  inline int ZlibErrorCode() const {
    return zerror_;
  }

  // 压缩流是否已到达末尾
  // 会读取 zlib 尾部，因此本流销毁后仍可继续读取底层流。
  bool ExpectAtEnd();

  // 实现 ZeroCopyInputStream ----------------------------------
  bool Next(const void** data, int* size);
  void BackUp(int count);
  bool Skip(int count);
  int64 ByteCount() const;

 private:
  Format format_;

  ZeroCopyInputStream* sub_stream_;

  z_stream zcontext_;
  int zerror_;

  void* output_buffer_;
  void* output_position_;
  size_t output_buffer_length_;

  int Inflate(int flush);
  void DoNextOutput(const void** data, int* size);

  GzipInputStream(const GzipInputStream&) = delete;
  GzipInputStream& operator=(const GzipInputStream&) = delete;
};

class GzipOutputStream : public AbstractCompressedOutputStream {
 public:
  // 构造函数使用的格式标识
  enum Format {
    // GZIP 流带有额外的文件属性头数据。
    GZIP = 1,

    // 更简单的 zlib 流格式。
    ZLIB = 2,
  };

  struct Options {
    // 默认为 GZIP。
    Format format;

    // 内部使用的缓冲大小，默认 64kB。
    int buffer_size;

    // 0~9 的压缩级别，0 为不压缩，9 为压缩率最高。默认 Z_DEFAULT_COMPRESSION（见 zlib.h）。
    int compression_level;

    // 默认 Z_DEFAULT_STRATEGY，也可设为 Z_FILTERED、Z_HUFFMAN_ONLY 或 Z_RLE。
    // 各常量的定义见 zlib.h 中 deflateInit2 的文档。
    int compression_strategy;

    Options();  // 以默认值初始化。
  };

  // 使用默认选项创建 GzipOutputStream。
  explicit GzipOutputStream(ZeroCopyOutputStream* sub_stream);

  // 使用指定选项创建 GzipOutputStream。
  GzipOutputStream(
      ZeroCopyOutputStream* sub_stream,
      const Options& options);

  // 已废弃：请改用上面的构造函数。
  GzipOutputStream(
      ZeroCopyOutputStream* sub_stream,
      Format format,
      int buffer_size = -1);

  virtual ~GzipOutputStream();

  // 返回最后一条错误信息，无错误时返回 NULL。
  inline const char* ZlibErrorMessage() const {
      return zcontext_.msg;
  }
  inline int ZlibErrorCode() const {
    return zerror_;
  }

  // 将已写入的数据刷新为压缩数据并写入底层流。
  // 必要时由调用方负责刷新底层流。
  // 在刷新点反复启停会降低压缩效率。
  // 无错误返回 true。
  virtual bool Flush();

  // 写出所有数据并关闭 gzip 流。
  // 必要时由调用方负责关闭底层流。
  // 无错误返回 true。
  virtual bool Close();

  // 实现 ZeroCopyOutputStream ---------------------------------
  bool Next(void** data, int* size);
  void BackUp(int count);
  int64 ByteCount() const;

 private:
  ZeroCopyOutputStream* sub_stream_;
  // 调用 sub_stream_ 的 Next() 得到的结果
  void* sub_data_;
  int sub_data_size_;

  z_stream zcontext_;
  int zerror_;
  void* input_buffer_;
  size_t input_buffer_length_;

  // 构造函数公共代码。
  void Init(ZeroCopyOutputStream* sub_stream, const Options& options);

  // 执行压缩。
  // 接收 zlib flush 模式。
  // 返回 zlib 错误码。
  int Deflate(int flush);

  GzipOutputStream(const GzipOutputStream&) = delete;
  GzipOutputStream& operator=(const GzipOutputStream&) = delete;
};

} 
} // export
