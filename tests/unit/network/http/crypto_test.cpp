#include <map>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <iostream>
#include <memory>
#include <cmath>
#include <iomanip>
#include <istream>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <openssl/sha.h>
#include <glaze/glaze.hpp>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <regex>
#include <algorithm>
#include <openssl/ssl.h>
#include <asio.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <type_traits>
#include <utility>
#include <string.h>
#include <climits>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sstream>
#include <string>
#include <cstdint>
#include <cstddef>

import gb.net.http;
import gb.test.common;

// ============================================================================
// tests/unit/network/http/crypto_test.cpp — Base64 / hex / 摘要算法
// ============================================================================



using gb::http::Crypto;

TEST_CASE("http crypto: Base64 已知向量与往返", "[unit][http][crypto]")
{
    REQUIRE(Crypto::Base64::encode("") == "");
    REQUIRE(Crypto::Base64::encode("f") == "Zg==");
    REQUIRE(Crypto::Base64::encode("fo") == "Zm8=");
    REQUIRE(Crypto::Base64::encode("foo") == "Zm9v");
    REQUIRE(Crypto::Base64::encode("foobar") == "Zm9vYmFy");
    REQUIRE(Crypto::Base64::decode("Zm9vYmFy") == "foobar");
    REQUIRE(Crypto::Base64::decode("") == "");

    for (size_t n : {1u, 2u, 3u, 7u, 64u, 1023u})
    {
        const std::string raw = testutil::RandomBytes(n, static_cast<uint32_t>(n));
        const std::string b64 = Crypto::Base64::encode(raw);
        REQUIRE(b64.size() == ((n + 2) / 3) * 4);
        REQUIRE(Crypto::Base64::decode(b64) == raw);
    }
}

TEST_CASE("http crypto: to_hex_string 字节序与零填充", "[unit][http][crypto]")
{
    REQUIRE(Crypto::to_hex_string("") == "");
    REQUIRE(Crypto::to_hex_string(std::string("\x00", 1)) == "00");
    REQUIRE(Crypto::to_hex_string(std::string("\x0F\x10\xFF", 3)) == "0f10ff");
    REQUIRE(Crypto::to_hex_string("abc") == "616263");
}

TEST_CASE("http crypto: md5/sha1/sha256/sha512 已知向量", "[unit][http][crypto]")
{
    REQUIRE(Crypto::to_hex_string(Crypto::md5("")) == "d41d8cd98f00b204e9800998ecf8427e");
    REQUIRE(Crypto::to_hex_string(Crypto::md5("abc")) == "900150983cd24fb0d6963f7d28e17f72");
    REQUIRE(Crypto::to_hex_string(Crypto::sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    REQUIRE(Crypto::to_hex_string(Crypto::sha256("abc")) ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(Crypto::to_hex_string(Crypto::sha512("abc")) ==
            "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
}

TEST_CASE("http crypto: 多轮迭代等价于反复哈希", "[unit][http][crypto]")
{
    const std::string once = Crypto::md5("abc");
    REQUIRE(Crypto::md5("abc", 2) == Crypto::md5(once));
    REQUIRE(Crypto::sha1("abc", 3) == Crypto::sha1(Crypto::sha1(Crypto::sha1("abc"))));
    REQUIRE(Crypto::sha256("abc", 2) == Crypto::sha256(Crypto::sha256("abc")));
    REQUIRE(Crypto::sha512("abc", 2) == Crypto::sha512(Crypto::sha512("abc")));
}

TEST_CASE("http crypto: stream 摘要与 string 摘要一致", "[unit][http][crypto]")
{
    const std::string raw = testutil::PatternBytes(200000); // 跨 131072 缓冲
    std::istringstream ss(raw);
    REQUIRE(Crypto::md5(ss) == Crypto::md5(raw));
    std::istringstream ss1(raw);
    REQUIRE(Crypto::sha1(ss1) == Crypto::sha1(raw));
    std::istringstream ss2(raw);
    REQUIRE(Crypto::sha256(ss2) == Crypto::sha256(raw));
    std::istringstream ss3(raw);
    REQUIRE(Crypto::sha512(ss3) == Crypto::sha512(raw));
}

TEST_CASE("http crypto: pbkdf2 确定性与长度", "[unit][http][crypto]")
{
    const auto a = Crypto::pbkdf2("password", "salt", 1000, 32);
    const auto b = Crypto::pbkdf2("password", "salt", 1000, 32);
    REQUIRE(a == b);
    REQUIRE(a.size() == 32);
    REQUIRE(Crypto::pbkdf2("password", "salt", 1000, 16).size() == 16);
    REQUIRE(Crypto::pbkdf2("password", "other", 1000, 32) != a);
    REQUIRE(Crypto::pbkdf2("password", "salt", 2000, 32) != a);
}
