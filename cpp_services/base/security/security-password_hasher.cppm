// ============================================================================
// gb.base.security : password_hasher — Argon2id 密码哈希与校验
// ============================================================================
module;
#include <cstdint>
#include <string>
#include <string_view>

export module gb.base.security : password_hasher;
export {
// 密码哈希与校验（Argon2id，PHC 字符串格式）。
//
// - 新哈希一律使用 Argon2id（m=19456 KiB, t=2, p=1，salt 16B，hash 32B，OWASP 建议下限）。
// - 仅接受 Argon2id PHC 格式；历史 64 位无盐 MD5 等旧格式一律校验失败（测试工程无历史账号兼容义务）。
// - 旧参数 Argon2id（前缀不是当前 m/t/p 参数）匹配时返回 OkNeedsRehash，由调用方回写升级。
// - 哈希/校验为 CPU+内存密集操作（约 20ms/次），不要在持有锁或 IO 回调里无节制调用。
//
// 用法：
//   const std::string stored = gb::security::PasswordHasher::Hash(pwd);
//   auto r = gb::security::PasswordHasher::Verify(pwd, stored);
//   if (r == PasswordVerifyResult::OkNeedsRehash) { /* UPDATE users SET password = Hash(pwd) */ }

namespace gb::security
{

/// 密码校验结果。
enum class PasswordVerifyResult
{
    Failed,        ///< 不匹配，或哈希格式非法
    Ok,            ///< 匹配，且为当前参数下的 Argon2id 哈希
    OkNeedsRehash, ///< 匹配，但为旧参数 Argon2id 哈希，登录成功后应重算回写
};

class PasswordHasher
{
public:
    /// 生成 PHC 格式哈希串：`$argon2id$v=19$m=19456,t=2,p=1$<salt>$<hash>`。
    /// 失败（随机源/内存不足）返回空串。
    static std::string Hash(std::string_view password);

    /// 校验明文密码与已存哈希（仅 Argon2id PHC；非该格式一律失败）。
    static PasswordVerifyResult Verify(std::string_view password, std::string_view stored);

    /// 是否为当前参数下的 Argon2id 哈希（无需升级）。
    static bool IsCurrentFormat(std::string_view stored);

    /// 固定哈希（首次调用时计算）：用于“用户不存在”分支，使登录失败耗时与存在用户一致，
    /// 降低按响应时间枚举用户名的风险。
    static const std::string& DummyHash();

    static constexpr uint32_t kMemoryKiB   = 19456; // 19 MiB
    static constexpr uint32_t kTimeCost    = 2;
    static constexpr uint32_t kParallelism = 1;
    static constexpr uint32_t kSaltBytes   = 16;
    static constexpr uint32_t kHashBytes   = 32;
};

} // namespace gb::security
} // export
