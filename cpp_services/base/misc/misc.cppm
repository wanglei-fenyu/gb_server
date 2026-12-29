// ============================================================================
// gb.base.misc — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：misc/atomic.h, misc/singleton.h, misc/timer_help.h, misc/util_string.h, misc/md5.hpp, misc/env_file.h, misc/res_path.h, misc/snowflake.h
// ============================================================================
module;
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

export module gb.base.misc;
export import gb.base.define;
export {
namespace gb
{

template <typename T>
inline void atomic_inc(std::atomic<T>* n)
{
    n->fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
inline void atomic_dec(std::atomic<T>* n)
{
    n->fetch_sub(1, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_add_ret_old(std::atomic<T>* n, T v)
{
    return n->fetch_add(v, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_inc_ret_old(std::atomic<T>* n)
{
    return n->fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_dec_ret_old(std::atomic<T>* n)
{
    return n->fetch_sub(1, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_add_ret_old64(std::atomic<T>* n, T v)
{
    return n->fetch_add(v, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_inc_ret_old64(std::atomic<T>* n)
{
    return n->fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
inline T atomic_dec_ret_old64(std::atomic<T>* n)
{
    return n->fetch_sub(1, std::memory_order_relaxed);
}

template <typename T>
inline void atomic_add(std::atomic<T>* n, T v)
{
    n->fetch_add(v, std::memory_order_relaxed);
}

template <typename T>
inline void atomic_sub(std::atomic<T>* n, T v)
{
    n->fetch_sub(v, std::memory_order_relaxed);
}

template <typename T, typename C, typename D>
inline T atomic_cmpxchg(std::atomic<T>* n, C cmp, D dest)
{
    T old_value = cmp;
    n->compare_exchange_strong(old_value, dest, std::memory_order_seq_cst);
    return old_value;
}

template <typename T>
inline T atomic_swap(std::atomic<T>* lockword, T value)
{
    return lockword->exchange(value, std::memory_order_relaxed);
}

template <typename T, typename E, typename C>
inline T atomic_comp_swap(std::atomic<T>* lockword, E exchange, C comperand)
{
    T old_value = comperand;
    lockword->compare_exchange_strong(old_value, exchange, std::memory_order_seq_cst);
    return old_value;
}


} // namespace gb

/// 线程安全的 Meyer's Singleton。
/// - C++11 起函数局部静态初始化是线程安全的。
/// - 不使用 inline static 成员，避免 MSVC selectany 问题。
/// - 实例在程序退出时自动析构（reverse order）。
template <typename T>
class Singleton
{
public:
    static T* Instance()
    {
        static T instance;
        return &instance;
    }

protected:
    Singleton() = default;
    virtual ~Singleton() = default;
    Singleton(const Singleton&) = delete;
    Singleton& operator=(const Singleton&) = delete;
};

// ============================================================================
// common/misc/timer_help.h — steady_clock 时长换算（原 CHRONO_* 宏改为函数模板）
// ============================================================================

namespace gb::time_detail
{

template <typename Duration>
inline std::chrono::seconds ToSeconds(const Duration& d)
{
    return std::chrono::duration_cast<std::chrono::seconds>(d);
}

template <typename Duration>
inline std::chrono::microseconds ToMicroseconds(const Duration& d)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d);
}

} // namespace gb::time_detail

namespace strutil {

    /// 去除首尾空白（空格/制表符/换行）。
    inline std::string_view trim_view(std::string_view s) {
        auto is_space = [](char c) {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
        };
        while (!s.empty() && is_space(s.front()))
            s.remove_prefix(1);
        while (!s.empty() && is_space(s.back()))
            s.remove_suffix(1);
        return s;
    }

    /// 严格解析端口号：仅接受十进制数字，范围 1..65535。
    /// 失败（含空串、非数字、尾部杂字符、越界）返回 false 且不修改 out。
    inline bool parse_port(std::string_view s, uint16_t& out) {
        s = trim_view(s);
        if (s.empty())
            return false;
        // from_chars 不接受前导 '+'，也不接受空白，正好符合严格校验
        uint32_t value = 0;
        const char* begin = s.data();
        const char* end   = begin + s.size();
        auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc() || ptr != end)
            return false;
        if (value == 0 || value > 65535)
            return false;
        out = static_cast<uint16_t>(value);
        return true;
    }

    /// 严格解析有符号整数（可选前导 -），要求整串匹配。
    inline bool parse_int(std::string_view s, int& out) {
        s = trim_view(s);
        if (s.empty())
            return false;
        int value = 0;
        const char* begin = s.data();
        const char* end   = begin + s.size();
        auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc() || ptr != end)
            return false;
        out = value;
        return true;
    }

    //inline int stricmp( char const* c1, char const* c2 ) {
    //    return engine_stricmp( c1, c2 );
    //}

    inline std::string format( const char * _format, ... ) {
        va_list args1;
        va_start( args1, _format );

        va_list args2;
        va_copy( args2, args1 );

        // 先测量所需长度；注意结果可能短于 SSO capacity，
        // 必须按实际长度 resize 后再写入，否则返回的 string size 为 0
        const int num_of_chars = std::vsnprintf( nullptr, 0, _format, args1 );
        va_end( args1 );

        if ( num_of_chars <= 0 ) {
            va_end( args2 );
            return {};
        }

        std::string str( static_cast<size_t>( num_of_chars ) + 1, '\0' );
        std::vsnprintf( str.data( ), str.size( ), _format, args2 );
        va_end( args2 );

        str.resize( static_cast<size_t>( num_of_chars ) );
        return str;
    }

    inline std::string trim( const std::string &s ) {
        std::string::const_iterator it = s.begin( );
        while ( it != s.end( ) && isspace( *it ) )
            ++it;

        std::string::const_reverse_iterator rit = s.rbegin( );
        while ( rit.base( ) != it && isspace( *rit ) )
            ++rit;

        return std::string( it, rit.base( ) );
    }

    // 字符串替换
    inline int replace( std::string& str, const std::string& pattern, const std::string& newpat ) {
        int count = 0;
        const size_t nsize = newpat.size( );
        const size_t psize = pattern.size( );

        for ( size_t pos = str.find( pattern, 0 );
            pos != std::string::npos;
            pos = str.find( pattern, pos + nsize ) ) {
            str.replace( pos, psize, newpat );
            count++;
        }

        return count;
    }

    template<typename T>
    inline void split( const std::basic_string<T>& s, T c, std::vector< std::basic_string<T> > &v ) {
        if ( s.size( ) == 0 )
            return;

        typename std::basic_string< T >::size_type i = 0;
        typename std::basic_string< T >::size_type j = s.find( c );

        while ( j != std::basic_string<T>::npos ) {
            std::basic_string<T> buf = s.substr( i, j - i );

            if ( buf.size( ) > 0 )
                v.push_back( buf );

            i = ++j; j = s.find( c, j );
        }

        if ( j == std::basic_string<T>::npos ) {
            std::basic_string<T> buf = s.substr( i, s.length( ) - i );
            if ( buf.size( ) > 0 )
                v.push_back( buf );
        }
    }
}

// #include <compare>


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

// ============================================================================
// common/misc/env_file.h — dotenv 文件解析
//
// 规则（C++ 与 Go 服务实现完全一致）：
//   - 逐行读取，容忍 CRLF；空行与以 # 开头的行忽略
//   - 可选 "export " 前缀
//   - KEY=VALUE，等号两侧空白被剥离
//   - VALUE 可用成对单/双引号包裹；未加引号时忽略 " #" 之后的行尾注释
//   - KEY 只允许 [A-Za-z0-9_.]（项目内统一使用 GB_ / SVC_ 前缀）
//
// .env 是敏感信息的默认来源；进程环境变量优先级更高，可覆盖同名键（见 config_loader）。
// ============================================================================

namespace gb::config
{

using EnvMap = std::map<std::string, std::string>;

/// 读取 .env 文件。文件不存在时返回 false 且 err 带路径；
/// 解析错误（非法 key / 未闭合引号）同样返回 false 并带行号。
bool ReadEnvFile(const std::string& path, EnvMap& out, std::string& err);

/// 解析内存中的 dotenv 文本（供测试与 Go 侧语义对齐用）。
bool ParseEnvText(const std::string& text, EnvMap& out, std::string& err);

} // namespace gb::config

class ResPath : public Singleton<ResPath>
{
public:
    ResPath();
    void SetResRootPath(const std::string& path);
	std::string FindResPath(const std::string& res);
	std::string FindResPath(const char* res);
    std::string GetCurrentExePath();
	std::string GetCurrentExeDirectory();

private:
	std::string _resPath;
};

// ============================================================================
// common/misc/snowflake.h — 雪花 ID 生成器（C++ / Go 共用的位域契约）
//
// 64 位布局（高位 → 低位）：
//   1 位  符号位      恒 0（ID 为正有符号整数，JSON / JS / PG BIGINT 友好）
//  41 位  毫秒时间戳  相对 kEpochMs 的偏移（约 69.7 年，到 2095 年）
//   5 位  服务类型    APP_TYPE（1..31，当前 1..7：db/game/scene/gateway/login/mail/chat）
//   7 位  实例号      进程实例号（1..127；config.yml 实例上限 kMaxInstanceId=100）
//  10 位  序列号      同一毫秒同一节点 0..1023，溢出顺延到下一毫秒
//
// 每个进程只建一个生成器（同实例号的多个 Worker/线程共享，构造后并发安全）：
// 服务类型取 APP_TYPE，实例号取 InstanceId()；不同服务类型/实例天然不冲突，
// db 注册玩家、game 生成房间/实体等都用同一套规则，不额外维护"服务类型"枚举。
//
// 时钟回拨：用逻辑时钟兜底——时间不倒退，继续在 last_ms 上递增序列，
// 序列溢出则推进 1ms，保证生成结果严格单调递增且不重复。
// ============================================================================

namespace gb
{

/// 解包后的雪花 ID 字段（time_ms 为绝对 Unix 毫秒）。
struct SnowflakeFields
{
    uint64_t time_ms{0};
    int      app_type{0};
    int      instance{0};
    uint32_t sequence{0};
};

class Snowflake
{
public:
    /// 自定义纪元：2026-01-01 00:00:00 UTC（41 位毫秒约可用到 2095 年）。
    static constexpr uint64_t kEpochMs       = 1767225600000ULL;
    static constexpr int      kTimeBits      = 41;
    static constexpr int      kTypeBits      = 5;
    static constexpr int      kInstanceBits  = 7;
    static constexpr int      kSequenceBits  = 10;
    static constexpr int      kMaxAppType    = (1 << kTypeBits) - 1;      // 31
    static constexpr int      kMaxInstance   = (1 << kInstanceBits) - 1;  // 127
    static constexpr uint32_t kSequenceMask  = (1u << kSequenceBits) - 1; // 1023
    static constexpr uint64_t kMaxTimeOffset = (1ULL << kTimeBits) - 1;

    /// app_type 1..31、instance_id 1..127；越界时构造对象无效（Valid()==false），Next() 返回 0。
    Snowflake(int app_type, int instance_id);

    bool Valid() const { return err_.empty(); }
    const std::string& Error() const { return err_; }
    int  AppType() const { return app_type_; }
    int  InstanceId() const { return instance_; }

    /// 取系统当前时间生成下一个 ID；对象无效或时间位耗尽时返回 0。
    uint64_t Next();
    /// 测试/回放用：以指定"当前 Unix 毫秒"推进生成器；其余语义同 Next()。
    uint64_t NextAt(uint64_t now_ms);

    /// 按位域拼装 ID（time_ms 为绝对 Unix 毫秒）；字段越界或时间不在 41 位范围内返回 0。
    static uint64_t Compose(uint64_t time_ms, int app_type, int instance_id, uint32_t sequence);
    /// 解包 ID（0 或高位有符号位为 1 时返回全 0 字段，可用 time_ms==0 判非法）。
    static SnowflakeFields Decompose(uint64_t id);

private:
    uint64_t NextLocked(uint64_t now_ms);

    int         app_type_{0};
    int         instance_{0};
    std::string err_;
    std::mutex  mutex_;
    bool        has_last_{false};
    uint64_t    last_ms_{0};
    uint32_t    seq_{0};
};

} // namespace gb
} // export
