#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <string_view>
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
#include <unordered_map>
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
#include <string>
#include <vector>
#include <cstdint>

import gb.base.misc;
import gb.test.common;

// ============================================================================
// tests/unit/misc/util_string_test.cpp — strutil 字符串工具边界
// ============================================================================



TEST_CASE("strutil: trim_view 去除全部空白且不改原串", "[unit][strutil]")
{
    const std::string raw = " \t\r\n\f\v  abc  \v\f\n\r\t ";
    REQUIRE(strutil::trim_view(raw) == "abc");
    REQUIRE(raw.size() > 3);
    REQUIRE(strutil::trim_view("   ") == "");
    REQUIRE(strutil::trim_view("") == "");
    REQUIRE(strutil::trim_view("abc") == "abc");
    REQUIRE(strutil::trim_view("a b") == "a b");
    REQUIRE(strutil::trim_view("\n a \t b \r") == "a \t b");
}

TEST_CASE("strutil: format 长度与内容正确（含 SSO 短串）", "[unit][strutil]")
{
    REQUIRE(strutil::format("%s", "a") == "a");
    REQUIRE(strutil::format("%d", 0) == "0");
    REQUIRE(strutil::format("%s/%d/%.2f", "abc", 42, 1.5) == "abc/42/1.50");
    REQUIRE(strutil::format("") == "");
    REQUIRE(strutil::format("%s", "").empty());
    const std::string big = strutil::format("%s-%s", std::string(200, 'x').c_str(), "tail");
    REQUIRE(big.size() == 205);
    REQUIRE(big.substr(0, 3) == "xxx");
    REQUIRE(big.substr(200) == "-tail");
}

TEST_CASE("strutil: trim 与 trim_view 语义一致", "[unit][strutil]")
{
    REQUIRE(strutil::trim("  hello \n") == "hello");
    REQUIRE(strutil::trim("") == "");
    REQUIRE(strutil::trim("   ") == "");
    REQUIRE(strutil::trim("a b") == "a b");
    for (const char* s : {"", " ", "  a  ", "\t\n", "x"})
        REQUIRE(strutil::trim(s) == strutil::trim_view(s));
}

TEST_CASE("strutil: replace 全量替换与计数", "[unit][strutil]")
{
    std::string s = "a-b-a-c-a";
    REQUIRE(strutil::replace(s, "a", "X") == 3);
    REQUIRE(s == "X-b-X-c-X");
    REQUIRE(strutil::replace(s, "X", "") == 3);
    REQUIRE(s == "-b--c-");
    REQUIRE(strutil::replace(s, "missing", "Y") == 0);
    REQUIRE(s == "-b--c-");

    std::string grow = "aa";
    REQUIRE(strutil::replace(grow, "a", "aa") == 2);
    REQUIRE(grow == "aaaa");
}

TEST_CASE("strutil: split 跳过空段、保留内部内容", "[unit][strutil]")
{
    std::vector<std::string> v;
    strutil::split(std::string(""), ',', v);
    REQUIRE(v.empty());

    strutil::split(std::string(",a,,b,"), ',', v);
    REQUIRE(v == std::vector<std::string>{"a", "b"});

    v.clear();
    strutil::split(std::string("a"), ',', v);
    REQUIRE(v == std::vector<std::string>{"a"});

    v.clear();
    strutil::split(std::string(" , "), ',', v);
    REQUIRE(v == std::vector<std::string>{" ", " "});

    std::vector<std::wstring> w;
    strutil::split(std::wstring(L"x;y;;z"), L';', w);
    REQUIRE(w == std::vector<std::wstring>{L"x", L"y", L"z"});
}

TEST_CASE("strutil: parse_port / parse_int 严格整串匹配", "[unit][strutil]")
{
    uint16_t p = 0;
    REQUIRE(strutil::parse_port(" 8080 ", p));
    REQUIRE(p == 8080);
    REQUIRE(strutil::parse_port("65535", p));
    REQUIRE(p == 65535);
    for (const char* bad : {"", "0", "65536", "+80", "80x", "-1", "  ", "1.5"})
    {
        p = 1234;
        REQUIRE_FALSE(strutil::parse_port(bad, p));
        REQUIRE(p == 1234); // 失败不修改 out
    }

    int n = 0;
    REQUIRE(strutil::parse_int(" -42 ", n));
    REQUIRE(n == -42);
    REQUIRE(strutil::parse_int("0", n));
    REQUIRE(n == 0);
    for (const char* bad : {"", "+1", "1x", "  ", "1.0", "999999999999999999999"})
    {
        n = 77;
        REQUIRE_FALSE(strutil::parse_int(bad, n));
        REQUIRE(n == 77);
    }
}
