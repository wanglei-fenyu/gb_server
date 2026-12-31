// ============================================================================
// gb.base.buffer : lz4 — LZ4 C 函数声明与 LZ4 压缩流
// ============================================================================
module;
#include <zlib.h>
#include <cstddef>
#include <cstdint>

export module gb.base.buffer : lz4;
import gb.base.define;
import gb.base.misc;
import :compression;
export {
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

namespace gb
{
class LZ4InputStream : public BlockCompressionInputStream {
 public:

  explicit LZ4InputStream(ZeroCopyInputStream* sub_stream, size_t max_output_bytes = kMaxDecompressedBytes) : BlockCompressionInputStream(sub_stream, max_output_bytes) {};

  CompressionError RawUncompress(const char* input, size_t compressed_size,
                                 char* output, size_t output_capacity,
                                 size_t& output_size) override;

  LZ4InputStream(const LZ4InputStream&) = delete;
  LZ4InputStream& operator=(const LZ4InputStream&) = delete;
};

class LZ4OutputStream : public BlockCompressionOutputStream {
 public:
  explicit LZ4OutputStream(ZeroCopyOutputStream* sub_stream) : BlockCompressionOutputStream(sub_stream) {};

  int RawCompress(const char* input_buffer, size_t input_size,
                  char* output_buffer, size_t output_capacity) override;

  LZ4OutputStream(const LZ4OutputStream&) = delete;
  LZ4OutputStream& operator=(const LZ4OutputStream&) = delete;
};
} // namespace gb
} // export
