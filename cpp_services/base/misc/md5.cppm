// ============================================================================
// gb.base.misc : md5 — MD5 哈希（原名 misc/md5.hpp）
// ============================================================================
module;
#include <array>
#include <cstdint>

export module gb.base.misc : md5;
export {
namespace gb::md5 {
	//////////////////////////////////////////////////////////////////////////////
	// 数据结构
	// 每一轮计算的数据表示为一个 uint32_t 四元组。
	struct IntermediateData {
		uint32_t a;
		uint32_t b;
		uint32_t c;
		uint32_t d;
	};
	////////////////////////////////////////////////////////////////////////////
	// 常量
	inline constexpr std::array<uint32_t, 64> kConstants = {
		{0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
		 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
		 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
		 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
		 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
		 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
		 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
		 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
		 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391} };
	inline constexpr std::array<uint32_t, 16> kShifts = {
		{7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21} };
	// 初始中间数据。
	inline constexpr IntermediateData kInitialIntermediateData{
		0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	//////////////////////////////////////////////////////////////////////////////
	// 本实现基于维基百科提供的伪代码：
	// https://en.wikipedia.org/wiki/MD5#Pseudocode
	struct MD5CE {
		// 单轮输入数据为 16 个 uint32_t（64 字节）。
		using RoundData = std::array<uint32_t, 16>;

		// 填充消息生成/提取
		// 根据消息长度计算填充后的消息长度。需要预留 1 字节的消息结束标记，
		// 以及 8 字节的 uint64_t 消息长度，再向上取整到 64 字节的倍数。
		static uint32_t GetPaddedMessageLength(const uint32_t n) {
			return (((n + 1 + 8) + 63) / 64) * 64;
		}
		// 提取 uint64_t 的第 |i| 个字节，|i == 0| 提取最低有效字节。
		// 要求 0 <= i < 8。
		static uint8_t ExtractByte(const uint64_t value, const uint32_t i) {
			//    DCHECK_LT(i, 8u);
			return static_cast<uint8_t>((value >> (i * 8)) & 0xff);
		}
		// 提取长度为 |n| 的消息的第 |i| 个填充字节。
		static uint8_t GetPaddedMessageByte(const char* data, const uint32_t n,
			const uint32_t m, const uint32_t i) {
			//    DCHECK_LT(i, m);
			//    DCHECK_LT(n, m);
			//    DCHECK_EQ(m % 64, 0u);
			if (i < n) {
				// 先输出消息本身...
				return data[i];
			}
			else if (i == n) {
				// ...再输出消息结束标记。
				return 0x80;
			}
			else if (i >= m - 8) {
				// 最后 8 个字节编码原始消息长度乘以 8。
				return ExtractByte(n * 8, i - (m - 8));
			}
			else {
				// 其余部分为填充的零字节。
				return 0;
			}
		}
		// 从填充消息中提取从位置 |i| 开始的 uint32_t。输入数据 |data| 长度为 |n|。
		// 字节按小端序处理。
		static uint32_t GetPaddedMessageWord(const char* data, const uint32_t n,
			const uint32_t m, const uint32_t i) {
			//    DCHECK_EQ(i % 4, 0u);
			//    DCHECK_LT(i, m);
			//    DCHECK_LT(n, m);
			//    DCHECK_EQ(m % 64, 0u);
			return static_cast<uint32_t>(GetPaddedMessageByte(data, n, m, i)) |
				static_cast<uint32_t>((GetPaddedMessageByte(data, n, m, i + 1))
					<< 8) |
				static_cast<uint32_t>((GetPaddedMessageByte(data, n, m, i + 2))
					<< 16) |
				static_cast<uint32_t>((GetPaddedMessageByte(data, n, m, i + 3))
					<< 24);
		}
		// 从长度为 |n| 字节的输入缓冲中，提取从偏移 |i| 开始的一轮数据。
		static RoundData GetRoundData(const char* data, const uint32_t n,
			const uint32_t m, const uint32_t i) {
			//    DCHECK_EQ(i % 64, 0u);
			//    DCHECK_LT(i, m);
			//    DCHECK_LT(n, m);
			//    DCHECK_EQ(m % 64, 0u);
			return RoundData{ {GetPaddedMessageWord(data, n, m, i),
							  GetPaddedMessageWord(data, n, m, i + 4),
							  GetPaddedMessageWord(data, n, m, i + 8),
							  GetPaddedMessageWord(data, n, m, i + 12),
							  GetPaddedMessageWord(data, n, m, i + 16),
							  GetPaddedMessageWord(data, n, m, i + 20),
							  GetPaddedMessageWord(data, n, m, i + 24),
							  GetPaddedMessageWord(data, n, m, i + 28),
							  GetPaddedMessageWord(data, n, m, i + 32),
							  GetPaddedMessageWord(data, n, m, i + 36),
							  GetPaddedMessageWord(data, n, m, i + 40),
							  GetPaddedMessageWord(data, n, m, i + 44),
							  GetPaddedMessageWord(data, n, m, i + 48),
							  GetPaddedMessageWord(data, n, m, i + 52),
							  GetPaddedMessageWord(data, n, m, i + 56),
							  GetPaddedMessageWord(data, n, m, i + 60)} };
		}
		//////////////////////////////////////////////////////////////////////////////
		// 哈希实现
		// 在计算的第 |i| 轮混合元素 |b|、|c| 和 |d|。
		static uint32_t CalcF(const uint32_t i, const uint32_t b, const uint32_t c,
			const uint32_t d) {
			//    DCHECK_LT(i, 64u);
			if (i < 16) {
				return d ^ (b & (c ^ d));
			}
			else if (i < 32) {
				return c ^ (d & (b ^ c));
			}
			else if (i < 48) {
				return b ^ c ^ d;
			}
			else {
				return c ^ (b | (~d));
			}
		}
		static uint32_t CalcF(const uint32_t i,
			const IntermediateData& intermediate) {
			return CalcF(i, intermediate.b, intermediate.c, intermediate.d);
		}
		// 计算第 |i| 轮的索引函数。
		static uint32_t CalcG(const uint32_t i) {
			//    DCHECK_LT(i, 64u);
			if (i < 16) {
				return i;
			}
			else if (i < 32) {
				return (5 * i + 1) % 16;
			}
			else if (i < 48) {
				return (3 * i + 5) % 16;
			}
			else {
				return (7 * i) % 16;
			}
		}
		// 计算第 |i| 轮要应用的循环左移位数。
		static uint32_t GetShift(const uint32_t i) {
			//    DCHECK_LT(i, 64u);
			return kShifts[(i / 16) * 4 + (i % 4)];
		}
		// 将 |value| 循环左移 |bits| 位。
		static uint32_t LeftRotate(const uint32_t value, const uint32_t bits) {
			//    DCHECK_LT(bits, 32u);
			return (value << bits) | (value >> (32 - bits));
		}
		// 应用第 i 步混合。
		static IntermediateData ApplyStep(const uint32_t i, const RoundData& data,
			const IntermediateData& intermediate) {
			//    DCHECK_LT(i, 64u);
			const uint32_t g = CalcG(i);
			//    DCHECK_LT(g, 16u);
			const uint32_t f =
				CalcF(i, intermediate) + intermediate.a + kConstants[i] + data[g];
			const uint32_t s = GetShift(i);
			return IntermediateData{/* a */ intermediate.d,
				/* b */ intermediate.b + LeftRotate(f, s),
				/* c */ intermediate.b,
				/* d */ intermediate.c };
		}
		// 将两个 IntermediateData 相加。
		static IntermediateData Add(const IntermediateData& intermediate1,
			const IntermediateData& intermediate2) {
			return IntermediateData{
				intermediate1.a + intermediate2.a, intermediate1.b + intermediate2.b,
				intermediate1.c + intermediate2.c, intermediate1.d + intermediate2.d };
		}
		// 处理整条消息。
		static IntermediateData ProcessMessage(const char* message,
			const uint32_t n) {
			const uint32_t m = GetPaddedMessageLength(n);
			IntermediateData intermediate0 = kInitialIntermediateData;
			for (uint32_t offset = 0; offset < m; offset += 64) {
				RoundData data = GetRoundData(message, n, m, offset);
				IntermediateData intermediate1 = intermediate0;
				for (uint32_t i = 0; i < 64; ++i)
					intermediate1 = ApplyStep(i, data, intermediate1);
				intermediate0 = Add(intermediate0, intermediate1);
			}
			return intermediate0;
		}
		//////////////////////////////////////////////////////////////////////////////
		// 辅助函数
		static uint32_t StringLength(const char* string) {
			const char* end = string;
			while (*end != 0)
				++end;
			// 双重检查精度丢失的转换是否安全。
			//    DCHECK(end >= string);
			//    DCHECK(static_cast<std::ptrdiff_t>(static_cast<uint32_t>(end -
			//    string)) ==
			//           (end - string));
			return static_cast<uint32_t>(end - string);
		}
		static uint32_t SwapEndian(uint32_t a) {
			return ((a & 0xff) << 24) | (((a >> 8) & 0xff) << 16) |
				(((a >> 16) & 0xff) << 8) | ((a >> 24) & 0xff);
		}
		//////////////////////////////////////////////////////////////////////////////
		// 包装函数
		static uint64_t Hash64(const char* data, uint32_t n) {
			IntermediateData intermediate = ProcessMessage(data, n);
			return (static_cast<uint64_t>(SwapEndian(intermediate.a)) << 32) |
				static_cast<uint64_t>(SwapEndian(intermediate.b));
		}
		static uint32_t Hash32(const char* data, uint32_t n) {
			IntermediateData intermediate = ProcessMessage(data, n);
			return SwapEndian(intermediate.a);
		}
	};
	// https://chromium.googlesource.com/chromium/src/base/+/refs/heads/main/hash/md5__internal.h
	inline uint32_t MD5Hash32(const char* string) {
		return MD5CE::Hash32(string, MD5CE::StringLength(string));
	}
	inline uint32_t MD5Hash32(const char* string, uint32_t length) {
		return MD5CE::Hash32(string, length);
	}

	inline uint64_t MD5Hash64(const char* string)
	{
		return MD5CE::Hash64(string, MD5CE::StringLength(string));
	}
} // namespace gb::md5
} // export
