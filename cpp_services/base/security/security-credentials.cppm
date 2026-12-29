// ============================================================================
// gb.base.security : credentials — 账号与密码格式校验
// ============================================================================
module;
#include <cstddef>
#include <string>
#include <string_view>

export module gb.base.security : credentials;
export {
// 账号/密码格式校验（注册与登录入口共用）。
// 错误文案保持通用（不区分“太长/含非法字符”等细节），避免给探测者提供额外信息。

namespace gb::security
{

inline constexpr size_t kUsernameMinLen = 3;
inline constexpr size_t kUsernameMaxLen = 32;
inline constexpr size_t kPasswordMinLen = 8;
inline constexpr size_t kPasswordMaxLen = 128;

/// 校验用户名：3..32 字符，仅允许 ASCII 字母、数字、下划线。
bool ValidateUsername(std::string_view username, std::string& err);

/// 校验密码：8..128 字节，不允许控制字符（< 0x20 或 0x7F）。
bool ValidatePassword(std::string_view password, std::string& err);

} // namespace gb::security
} // export
