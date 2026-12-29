// ============================================================================
// gb.base.security : token — 会话 token 生成与存储哈希
// ============================================================================
module;
#include <cstddef>
#include <string>
#include <string_view>

export module gb.base.security : token;
export {
// 会话 token 生成与哈希（基于 OpenSSL）。
//
// 设计：
//   - 客户端持有明文 token（64 位小写十六进制，32 字节随机数）；
//   - 服务端/Redis 只存 SHA-256(token) 十六进制串，即使 Redis 数据泄露也无法直接冒用；
//   - Redis 键：session:<token_hash> -> username（TTL），
//              session_user:<username> -> 当前有效 token_hash（TTL，新登录覆盖实现顶号）。

namespace gb::security
{

inline constexpr size_t kSessionTokenBytes  = 32;
inline constexpr size_t kSessionTokenHexLen = kSessionTokenBytes * 2; // 64

/// 生成会话 token（32 字节随机数的 64 位小写十六进制串）。失败返回空串。
std::string GenerateSessionToken();

/// token 的存储哈希：SHA-256(token) 的小写十六进制串（64 字符）。
std::string HashSessionToken(std::string_view token);

/// 校验 token 格式（恰好 64 位小写十六进制）。
bool IsWellFormedSessionToken(std::string_view token);

} // namespace gb::security
} // export
