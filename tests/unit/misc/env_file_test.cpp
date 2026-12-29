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
#include <asio.hpp>
#include <cstring>
#include <filesystem>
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
#include <fstream>
#include <string>

import gb.base.misc;
import gb.test.common;

// ============================================================================
// tests/unit/misc/env_file_test.cpp — .env 文本解析细粒度边界
// ============================================================================



namespace
{
using gb::config::EnvMap;

std::string TmpFile(const std::string& name, const std::string& content)
{
    const auto path = (testutil::ProjectRoot() / "tests" / "fixtures" / name).string();
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
    return path;
}
}

TEST_CASE("env_file: 注释、空行、空白与 export 前缀", "[unit][env]")
{
    EnvMap out;
    std::string err;
    REQUIRE(gb::config::ParseEnvText(
        "# comment\n\n   \t\nexport A=1\n  B = 2  \nC=3 # tail\nD= # only comment\n", out, err));
    REQUIRE(err.empty());
    REQUIRE(out.size() == 4);
    REQUIRE(out["A"] == "1");
    REQUIRE(out["B"] == "2");
    REQUIRE(out["C"] == "3");
    REQUIRE(out["D"] == "");
}

TEST_CASE("env_file: 引号、CRLF、重复 key 后写覆盖", "[unit][env]")
{
    EnvMap out;
    std::string err;
    REQUIRE(gb::config::ParseEnvText(
        "A=\"hello world\"\r\nB='quoted # not comment'\r\nA=second\r\nC=\"x\" # after\r\n",
        out, err));
    REQUIRE(out["A"] == "second");
    REQUIRE(out["B"] == "quoted # not comment");
    REQUIRE(out["C"] == "x");
    REQUIRE(out.size() == 3);
}

TEST_CASE("env_file: KEY 合法字符集与非法输入报错", "[unit][env]")
{
    EnvMap out;
    std::string err;
    REQUIRE(gb::config::ParseEnvText("A.B_1-2=x\n", out, err) == false); // '-' 非法
    REQUIRE(err.find("第 1 行") != std::string::npos);
    REQUIRE(out.empty());

    err.clear();
    REQUIRE(gb::config::ParseEnvText("A.B_1=x\n", out, err));
    REQUIRE(out["A.B_1"] == "x");

    for (const char* bad : {"NO_EQUAL", "A=\"unterminated", "=value", "A B=v"})
    {
        out.clear(); err.clear();
        REQUIRE_FALSE(gb::config::ParseEnvText(bad, out, err));
        REQUIRE_FALSE(err.empty());
        REQUIRE(out.empty()); // 失败时清空
    }
}

TEST_CASE("env_file: ReadEnvFile 读取真实文件与缺失文件", "[unit][env]")
{
    const std::string path = TmpFile("env_file_case.env", "X=from_file\r\nY=\"two words\"\r\n");
    EnvMap out;
    std::string err;
    REQUIRE(gb::config::ReadEnvFile(path, out, err));
    REQUIRE(out["X"] == "from_file");
    REQUIRE(out["Y"] == "two words");

    out.clear();
    REQUIRE_FALSE(gb::config::ReadEnvFile(path + ".missing", out, err));
    REQUIRE(err.find("无法读取") != std::string::npos);
    REQUIRE(out.empty());

    std::remove(path.c_str());
}
