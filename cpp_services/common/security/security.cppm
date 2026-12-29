// ============================================================================
// gb.base.security — 由 gb_base 原头文件合并而来（S4 模块化）
// 源：security/credentials.h, security/crypto_util.h, security/password_hasher.h, security/rate_limiter.h, security/token.h
// ============================================================================
module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

export module gb.base.security;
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

// 密码哈希与校验（Argon2id，PHC 字符串格式）。
//
// - 新哈希一律使用 Argon2id（m=19456 KiB, t=2, p=1，salt 16B，hash 32B，OWASP 建议下限）。
// - 校验兼容历史 MD5 哈希（64 位十进制整数），匹配时返回 OkNeedsRehash，
//   由调用方在登录成功后回写升级为 Argon2id。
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
    OkNeedsRehash, ///< 匹配，但为历史 MD5 或旧参数哈希，登录成功后应重算回写
};

class PasswordHasher
{
public:
    /// 生成 PHC 格式哈希串：`$argon2id$v=19$m=19456,t=2,p=1$<salt>$<hash>`。
    /// 失败（随机源/内存不足）返回空串。
    static std::string Hash(std::string_view password);

    /// 校验明文密码与已存哈希（Argon2id PHC 或历史 MD5）。
    static PasswordVerifyResult Verify(std::string_view password, std::string_view stored);

    /// 是否为当前参数下的 Argon2id 哈希（无需升级）。
    static bool IsCurrentFormat(std::string_view stored);

    /// 是否为历史 MD5 哈希（纯十进制数字串，1..20 位）。
    static bool IsLegacyMd5(std::string_view stored);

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

// 固定窗口限流器（进程内）。
//
// 用于登录/注册接口按 IP、用户名限流：
//   FixedWindowLimiter limiter;
//   if (!limiter.Allow("login:ip:" + ip, now_ms, 20, 60000)) { /* 429 */ }
//
// 注意：非线程安全，请在单一线程（如 HTTP 所在的 io_context 线程）调用。
// 条目数有上限：超过 max_keys 时先清理过期窗口，仍超限则整体清空（宁可短暂放宽也不无限增长）。

namespace gb::security
{

class FixedWindowLimiter
{
public:
    explicit FixedWindowLimiter(size_t max_keys = 100000);

    /// 尝试放行一次。key 为空 / limit<=0 / window_ms<=0 时拒绝。
    /// now_ms 由调用方传入（单调时钟毫秒，便于测试注入）。
    bool Allow(std::string_view key, int64_t now_ms, int limit, int64_t window_ms);

    /// 清空全部计数。
    void Reset();

    /// 移除已过期窗口。
    void Prune(int64_t now_ms, int64_t window_ms);

    /// 当前跟踪的 key 数量。
    size_t Size() const { return entries_.size(); }

private:
    struct Entry
    {
        int64_t window_start_ms{0};
        int     count{0};
    };

    size_t                                  max_keys_;
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace gb::security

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
