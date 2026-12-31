module;
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <argon2.h>

#include <asio.hpp>
#include <asio/error.hpp>
module gb.base.security;

namespace gb::security
{

namespace
{

/// 当前参数对应的 PHC 前缀；Hash() 生成的串必然以它开头。
constexpr std::string_view kCurrentPrefix = "$argon2id$v=19$m=19456,t=2,p=1$";
constexpr std::string_view kArgon2Prefix  = "$argon2id$";

} // namespace

std::string PasswordHasher::Hash(std::string_view password)
{
    uint8_t salt[kSaltBytes];
    if (!RandomBytes(salt, sizeof(salt)))
        return {};

    const size_t encoded_len =
        argon2_encodedlen(kTimeCost, kMemoryKiB, kParallelism, kSaltBytes, kHashBytes, Argon2_id);
    if (encoded_len == 0)
        return {};

    // argon2_encodedlen 含结尾 NUL，额外多留 1 字节保险
    std::string encoded(encoded_len + 1, '\0');
    const int   rc = argon2id_hash_encoded(kTimeCost, kMemoryKiB, kParallelism,
                                           password.data(), static_cast<size_t>(password.size()),
                                           salt, sizeof(salt), kHashBytes,
                                           encoded.data(), encoded.size());
    if (rc != ARGON2_OK)
        return {};
    while (!encoded.empty() && encoded.back() == '\0')
        encoded.pop_back();
    return encoded;
}

PasswordVerifyResult PasswordHasher::Verify(std::string_view password, std::string_view stored)
{
    if (password.empty() || stored.empty())
        return PasswordVerifyResult::Failed;

    if (stored.rfind(kArgon2Prefix, 0) == 0)
    {
        // argon2id_verify 内部为常量时间比较；stored 来自数据库，需保证 NUL 结尾
        const std::string encoded(stored);
        if (argon2id_verify(encoded.c_str(), password.data(), static_cast<size_t>(password.size())) !=
            ARGON2_OK)
        {
            return PasswordVerifyResult::Failed;
        }
        return IsCurrentFormat(stored) ? PasswordVerifyResult::Ok : PasswordVerifyResult::OkNeedsRehash;
    }

    // 非 Argon2id PHC 格式（含历史 64 位无盐 MD5）一律拒绝：测试工程无历史账号兼容义务，
    // 保留快速弱哈希兼容只会扩大 DB 泄漏后的离线爆破面。
    return PasswordVerifyResult::Failed;
}

bool PasswordHasher::IsCurrentFormat(std::string_view stored)
{
    return stored.rfind(kCurrentPrefix, 0) == 0;
}

const std::string& PasswordHasher::DummyHash()
{
    static const std::string kDummy = []() {
        std::string h = Hash("gb-dummy-password-for-timing");
        // 极端情况下随机源失败，退回一个固定合法格式串（仅用于耗时对齐，不会通过校验）
        if (h.empty())
            h = "$argon2id$v=19$m=19456,t=2,p=1$AAAAAAAAAAAAAAAAAAAAAA$"
                "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
        return h;
    }();
    return kDummy;
}

} // namespace gb::security
