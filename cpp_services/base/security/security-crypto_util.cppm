// ============================================================================
// gb.base.security : crypto_util — 随机字节/SHA-256/十六进制/常量时间比较
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

export module gb.base.security : crypto_util;
export {
// 安全基础工具（基于 OpenSSL）：随机字节、SHA-256、十六进制编码、常量时间比较。
// 供密码哈希、会话 token、admin 鉴权等模块复用。

namespace gb::security
{

/// 填充 len 字节密码学随机数。失败（随机源不可用）返回 false。
bool RandomBytes(uint8_t* out, size_t len);

/// 生成 bytes 字节随机数的十六进制串（小写，长度 2*bytes）。失败返回空串。
std::string RandomHex(size_t bytes);

/// 计算 SHA-256 并输出小写十六进制串（64 字符）。
std::string Sha256Hex(std::string_view data);

/// 常量时间比较（长度不同直接返回 false；长度相同用 CRYPTO_memcmp 比较）。
bool ConstantTimeEquals(std::string_view a, std::string_view b);

/// 是否为小写十六进制串。
bool IsLowerHex(std::string_view s);

} // namespace gb::security
} // export
