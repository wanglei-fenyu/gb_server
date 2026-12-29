#include <cstdint>
#include <map>
#include <string_view>
#include <vector>
#include <asio.hpp>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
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
#include <spdlog/spdlog.h>
#include <source_location>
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
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include <filesystem>
#include <utility>

import gb.base.config;
import gb.test.common;

// ============================================================================
// tests/unit/config/config_value_test.cpp — 配置密钥注入解析单元测试
//
// 覆盖 gb::config::ResolveValue / ResolveSecret：
//   - 字面量（自动 trim）、空值（ResolveSecret 拒绝空口令）
//   - env:VAR 注入（存在/未设置/为空/缺少变量名）
//   - file:PATH 注入（去尾部 CR/LF/空文件/文件不存在/缺少路径）
// ============================================================================



using namespace testutil;

namespace
{

#if defined(_WIN32)
bool SetEnvVar(const char* name, const char* value)
{
    return _putenv_s(name, value ? value : "") == 0;
}
void UnsetEnvVar(const char* name)
{
    _putenv_s(name, "");
}
#else
bool SetEnvVar(const char* name, const char* value)
{
    if (!value)
    {
        unsetenv(name);
        return true;
    }
    return setenv(name, value, 1) == 0;
}
void UnsetEnvVar(const char* name)
{
    unsetenv(name);
}
#endif

/// 临时环境变量：析构时清理
struct ScopedEnv
{
    std::string name;

    ScopedEnv(std::string n, const char* value)
        : name(std::move(n))
    {
        UnsetEnvVar(name.c_str());
        if (value)
            SetEnvVar(name.c_str(), value);
    }
    ~ScopedEnv() { UnsetEnvVar(name.c_str()); }
};

/// 临时密钥文件：析构时删除
struct TempSecretFile
{
    std::string path;

    TempSecretFile()
    {
        path = (std::filesystem::temp_directory_path() /
                ("gb_cfg_value_" +
                 std::to_string(static_cast<long long>(
                     std::chrono::steady_clock::now().time_since_epoch().count())) +
                 ".secret"))
                   .string();
    }
    ~TempSecretFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    void Write(const std::string& content) const
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
};

} // namespace

TEST_CASE("config_value: 字面量解析并去除首尾空白", "[unit][config]")
{
    std::string out;
    std::string err;

    REQUIRE(gb::config::ResolveValue("  s3cret \t", out, err));
    REQUIRE(out == "s3cret");
    REQUIRE(err.empty());

    // ResolveValue 允许空字面量
    REQUIRE(gb::config::ResolveValue("   ", out, err));
    REQUIRE(out.empty());

    // ResolveSecret 拒绝空口令
    err.clear();
    REQUIRE_FALSE(gb::config::ResolveSecret("", out, err));
    REQUIRE(err.find("不能为空") != std::string::npos);
    err.clear();
    REQUIRE_FALSE(gb::config::ResolveSecret("   \t", out, err));
    REQUIRE(err.find("不能为空") != std::string::npos);
}

TEST_CASE("config_value: env: 注入", "[unit][config]")
{
    const std::string var = "GB_TEST_CFG_VALUE_SECRET";
    std::string out;
    std::string err;

    SECTION("变量已设置")
    {
        ScopedEnv env(var, "env-secret-123");
        REQUIRE(gb::config::ResolveSecret("env:" + var, out, err));
        REQUIRE(out == "env-secret-123");
        REQUIRE(gb::config::ResolveValue(" env:" + var + " ", out, err));
        REQUIRE(out == "env-secret-123");
    }

    SECTION("变量未设置")
    {
        ScopedEnv env(var, nullptr);
        REQUIRE_FALSE(gb::config::ResolveValue("env:" + var, out, err));
        REQUIRE(err.find("环境变量未设置或为空") != std::string::npos);
        REQUIRE(err.find(var) != std::string::npos);
    }

    SECTION("变量为空串视为未设置")
    {
        ScopedEnv env(var, "");
        err.clear();
        REQUIRE_FALSE(gb::config::ResolveSecret("env:" + var, out, err));
        REQUIRE(err.find("未设置或为空") != std::string::npos);
    }

    SECTION("缺少变量名")
    {
        err.clear();
        REQUIRE_FALSE(gb::config::ResolveValue("env:", out, err));
        REQUIRE(err.find("缺少环境变量名") != std::string::npos);
    }
}

TEST_CASE("config_value: file: 注入", "[unit][config]")
{
    TempSecretFile file;
    std::string     out;
    std::string     err;

    SECTION("读取文件并去掉末尾 CR/LF")
    {
        file.Write("file-secret-xyz\r\n");
        REQUIRE(gb::config::ResolveSecret("file:" + file.path, out, err));
        REQUIRE(out == "file-secret-xyz");

        file.Write("file-secret-lf\n");
        REQUIRE(gb::config::ResolveSecret(" file:" + file.path + " ", out, err));
        REQUIRE(out == "file-secret-lf");
    }

    SECTION("文件内容只有换行视为空")
    {
        file.Write("\r\n\n");
        err.clear();
        REQUIRE_FALSE(gb::config::ResolveSecret("file:" + file.path, out, err));
        REQUIRE(err.find("内容为空") != std::string::npos);
    }

    SECTION("文件不存在")
    {
        err.clear();
        REQUIRE_FALSE(gb::config::ResolveValue("file:" + file.path + ".not_exist", out, err));
        REQUIRE(err.find("无法读取密钥文件") != std::string::npos);
    }

    SECTION("缺少文件路径")
    {
        err.clear();
        REQUIRE_FALSE(gb::config::ResolveValue("file:   ", out, err));
        REQUIRE(err.find("缺少文件路径") != std::string::npos);
    }
}
