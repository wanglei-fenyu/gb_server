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


#include <cstdint>

#include <zlib.h>

#include <google/protobuf/io/zero_copy_stream.h>

#include "compressed_stream.h"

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

