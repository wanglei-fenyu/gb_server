// ============================================================================
// gb.base.buffer : gzip — Gzip 压缩流（zlib）
// ============================================================================
module;
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstddef>
#include <cstdint>
#include <memory>

export module gb.base.buffer : gzip;
import gb.base.define;
import gb.base.misc;
import :compression;
export {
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
      int buffer_size = -1,
      size_t max_output_bytes = kMaxDecompressedBytes);
  ~GzipInputStream() override;

  // 返回最后一条错误信息，无错误时返回 NULL。
  inline const char* ZlibErrorMessage() const {
      return zcontext_.msg;
  }
  inline int ZlibErrorCode() const {
      return zerror_;
  }

  // 压缩流是否已到达正常末尾（会推进读取；出错或截断返回 false）。
  bool ExpectAtEnd() override;

  // 实现 ZeroCopyInputStream ----------------------------------
  bool Next(const void** data, int* size) override;
  void BackUp(int count) override;
  bool Skip(int count) override;
  int64 ByteCount() const override;
  CompressionError Error() const override { return error_; }
  bool LimitExceeded() const { return limit_exceeded_; }

 private:
  bool FetchInput();

  Format format_;
  size_t max_output_bytes_;
  bool limit_exceeded_{false};
  CompressionError error_{CompressionError::None};

  ZeroCopyInputStream* sub_stream_;

  z_stream zcontext_;
  int zerror_;
  bool initialized_{false};
  bool member_finished_{false};
  bool eof_{false};

  void* output_buffer_;
  size_t output_buffer_length_;
  size_t produced_{0};
  size_t consumed_{0};
  size_t last_size_{0};
  size_t total_output_{0};
  size_t byte_count_{0};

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

  ~GzipOutputStream() override;

  // 返回最后一条错误信息，无错误时返回 NULL。
  inline const char* ZlibErrorMessage() const {
      return zcontext_.msg;
  }
  inline int ZlibErrorCode() const {
      return zerror_;
  }

  // 将已写入的数据刷新为压缩数据并写入底层流。
  // 必要时由调用方负责刷新底层流。
  // 无错误返回 true。
  bool Flush() override;

  // 写出所有数据并关闭 gzip 流。
  // 必要时由调用方负责关闭底层流。
  // 无错误返回 true。
  bool Close() override;

  CompressionError Error() const override { return error_; }

  // 实现 ZeroCopyOutputStream ---------------------------------
  bool Next(void** data, int* size) override;
  void BackUp(int count) override;
  int64 ByteCount() const override;

 private:
  ZeroCopyOutputStream* sub_stream_{nullptr};
  Options options_{};
  z_stream zcontext_{};
  int zerror_{Z_OK};
  CompressionError error_{CompressionError::None};
  bool initialized_{false};
  bool closed_{false};
  std::unique_ptr<char[]> input_buffer_;
  size_t buffer_size_{0};
  size_t pending_{0};
  size_t backed_up_{0};
  size_t byte_count_{0};

  // 构造函数公共代码。
  void Init(ZeroCopyOutputStream* sub_stream, const Options& options);

  // 驱动 zlib 压缩 pending_ - backed_up_ 字节，flush 为 zlib 刷新模式。
  bool DeflatePending(int flush);

  GzipOutputStream(const GzipOutputStream&) = delete;
  GzipOutputStream& operator=(const GzipOutputStream&) = delete;
};

}
} // export
