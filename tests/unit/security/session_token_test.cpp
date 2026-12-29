#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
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
#include <string>

import gb.base.security;
import gb.test.common;

using namespace gb::security;

TEST_CASE("session_token: 生成 64 位小写十六进制 token 且每次不同", "[unit][security]")
{
    const std::string t1 = GenerateSessionToken();
    const std::string t2 = GenerateSessionToken();
    REQUIRE(t1.size() == kSessionTokenHexLen);
    REQUIRE(t1.size() == 64);
    REQUIRE(IsLowerHex(t1));
    REQUIRE(IsWellFormedSessionToken(t1));
    REQUIRE(t1 != t2);
}

TEST_CASE("session_token: 格式校验拒绝非法输入", "[unit][security]")
{
    REQUIRE_FALSE(IsWellFormedSessionToken(""));
    REQUIRE_FALSE(IsWellFormedSessionToken(std::string(63, 'a')));
    REQUIRE_FALSE(IsWellFormedSessionToken(std::string(65, 'a')));
    REQUIRE_FALSE(IsWellFormedSessionToken(std::string(64, 'A'))); // 大写不接受
    REQUIRE_FALSE(IsWellFormedSessionToken(std::string(63, 'a') + "g"));
}

TEST_CASE("crypto_util: SHA-256 标准向量与空输入", "[unit][security]")
{
    REQUIRE(Sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(Sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(HashSessionToken("abc") == Sha256Hex("abc"));
    REQUIRE(HashSessionToken("").empty());
}

TEST_CASE("crypto_util: 常量时间比较语义", "[unit][security]")
{
    REQUIRE(ConstantTimeEquals("abc", "abc"));
    REQUIRE(ConstantTimeEquals("", ""));
    REQUIRE_FALSE(ConstantTimeEquals("abc", "abd"));
    REQUIRE_FALSE(ConstantTimeEquals("abc", "ab"));
    REQUIRE_FALSE(ConstantTimeEquals("abc", "abcd"));
}

TEST_CASE("crypto_util: RandomHex 长度与字符集", "[unit][security]")
{
    REQUIRE(RandomHex(16).size() == 32);
    REQUIRE(IsLowerHex(RandomHex(16)));
    REQUIRE(RandomHex(0).empty());
    REQUIRE(RandomHex(99999).empty()); // 超过上限拒绝
    REQUIRE(RandomHex(16) != RandomHex(16));
}
