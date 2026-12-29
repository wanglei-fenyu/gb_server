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
#include <string_view>
#include <vector>
#include <unordered_map>
#include <asio.hpp>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <thread>
#include <climits>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <argon2.h>
#include <string>

import gb.base.misc;
import gb.base.security;
import gb.test.common;

using gb::security::PasswordHasher;
using gb::security::PasswordVerifyResult;

TEST_CASE("password_hasher: Argon2id 哈希格式与校验", "[unit][security]")
{
    const std::string hash = PasswordHasher::Hash("correct horse battery");
    REQUIRE(hash.rfind("$argon2id$v=19$m=19456,t=2,p=1$", 0) == 0);
    REQUIRE(PasswordHasher::IsCurrentFormat(hash));
    REQUIRE_FALSE(PasswordHasher::IsLegacyMd5(hash));

    REQUIRE(PasswordHasher::Verify("correct horse battery", hash) == PasswordVerifyResult::Ok);
    REQUIRE(PasswordHasher::Verify("wrong password", hash) == PasswordVerifyResult::Failed);
    REQUIRE(PasswordHasher::Verify("", hash) == PasswordVerifyResult::Failed);
    REQUIRE(PasswordHasher::Verify("correct horse battery", "") == PasswordVerifyResult::Failed);
}

TEST_CASE("password_hasher: 同一密码两次哈希因随机盐不同", "[unit][security]")
{
    const std::string h1 = PasswordHasher::Hash("same-password-123");
    const std::string h2 = PasswordHasher::Hash("same-password-123");
    REQUIRE_FALSE(h1.empty());
    REQUIRE_FALSE(h2.empty());
    REQUIRE(h1 != h2);
    REQUIRE(PasswordHasher::Verify("same-password-123", h1) == PasswordVerifyResult::Ok);
    REQUIRE(PasswordHasher::Verify("same-password-123", h2) == PasswordVerifyResult::Ok);
}

TEST_CASE("password_hasher: 兼容历史 MD5 并标记需要升级", "[unit][security]")
{
    const std::string pwd    = "legacy-pass-1";
    const std::string legacy = std::to_string(gb::md5::MD5Hash64(pwd.c_str()));
    REQUIRE(PasswordHasher::IsLegacyMd5(legacy));
    REQUIRE_FALSE(PasswordHasher::IsCurrentFormat(legacy));

    REQUIRE(PasswordHasher::Verify(pwd, legacy) == PasswordVerifyResult::OkNeedsRehash);
    REQUIRE(PasswordHasher::Verify("legacy-pass-2", legacy) == PasswordVerifyResult::Failed);
}

TEST_CASE("password_hasher: 非法或未知格式一律失败", "[unit][security]")
{
    REQUIRE(PasswordHasher::Verify("x", "not-a-hash") == PasswordVerifyResult::Failed);
    REQUIRE(PasswordHasher::Verify("x", "$argon2id$garbage") == PasswordVerifyResult::Failed);
    // 21 位数字超出 uint64 十进制范围，不按历史 MD5 处理
    REQUIRE(PasswordHasher::Verify("x", "123456789012345678901") == PasswordVerifyResult::Failed);
    REQUIRE(PasswordHasher::IsLegacyMd5("") == false);
    REQUIRE(PasswordHasher::IsLegacyMd5("12a3") == false);
    REQUIRE(PasswordHasher::IsLegacyMd5("123") == true);
}

TEST_CASE("password_hasher: 旧参数 Argon2id 哈希校验通过但需重算", "[unit][security]")
{
    // 手工构造一组旧参数哈希（m=8 KiB, t=1, p=1），模拟未来提升参数后的升级路径
    const std::string pwd  = "old-param-password";
    const std::string salt = "0123456789abcdef";
    std::string       encoded(256, '\0');
    const int         rc = argon2id_hash_encoded(1, 8, 1, pwd.data(), pwd.size(), salt.data(),
                                                 salt.size(), 32, encoded.data(), encoded.size());
    REQUIRE(rc == ARGON2_OK);
    encoded.resize(std::char_traits<char>::length(encoded.c_str()));

    REQUIRE_FALSE(PasswordHasher::IsCurrentFormat(encoded));
    REQUIRE(PasswordHasher::Verify(pwd, encoded) == PasswordVerifyResult::OkNeedsRehash);
    REQUIRE(PasswordHasher::Verify("other", encoded) == PasswordVerifyResult::Failed);
}

TEST_CASE("password_hasher: DummyHash 为合法 Argon2id 且不接受任意密码", "[unit][security]")
{
    const std::string& dummy = PasswordHasher::DummyHash();
    REQUIRE(PasswordHasher::IsCurrentFormat(dummy));
    REQUIRE(PasswordHasher::Verify("anything", dummy) == PasswordVerifyResult::Failed);
    REQUIRE(PasswordHasher::Verify("", dummy) == PasswordVerifyResult::Failed);
    REQUIRE(&dummy == &PasswordHasher::DummyHash()); // 只计算一次
}

TEST_CASE("credentials: 用户名规则", "[unit][security]")
{
    std::string err;
    REQUIRE(gb::security::ValidateUsername("abc", err));
    REQUIRE(gb::security::ValidateUsername("User_01", err));
    REQUIRE(gb::security::ValidateUsername(std::string(32, 'a'), err));

    REQUIRE_FALSE(gb::security::ValidateUsername("", err));
    REQUIRE_FALSE(gb::security::ValidateUsername("ab", err));
    REQUIRE_FALSE(gb::security::ValidateUsername(std::string(33, 'a'), err));
    REQUIRE_FALSE(gb::security::ValidateUsername("a b", err));
    REQUIRE_FALSE(gb::security::ValidateUsername("中文名", err));
    REQUIRE_FALSE(gb::security::ValidateUsername("a-b", err));
    REQUIRE(err == "invalid username");
}

TEST_CASE("credentials: 密码规则", "[unit][security]")
{
    std::string err;
    REQUIRE(gb::security::ValidatePassword("12345678", err));
    REQUIRE(gb::security::ValidatePassword(std::string(128, 'p'), err));
    REQUIRE(gb::security::ValidatePassword("p@ss w0rd!~", err));

    REQUIRE_FALSE(gb::security::ValidatePassword("1234567", err));
    REQUIRE_FALSE(gb::security::ValidatePassword(std::string(129, 'p'), err));
    REQUIRE_FALSE(gb::security::ValidatePassword("bad\npass1", err));
    REQUIRE_FALSE(gb::security::ValidatePassword(std::string("a\0b12345", 8), err));
    REQUIRE(err == "invalid password");
}
