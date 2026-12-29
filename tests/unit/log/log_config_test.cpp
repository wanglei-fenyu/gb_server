#include <spdlog/spdlog.h>
#include <cstddef>
#include <memory>
#include <source_location>
#include <string_view>
#include <utility>
#include <asio.hpp>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <type_traits>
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
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

import gb.base.log;
import gb.test.common;

// ============================================================================
// tests/unit/log/log_config_test.cpp — 日志配置解析与运行时级别单元测试
//
// 覆盖 gb::logcfg：
//   - ParseLevel / LevelName 大小写、别名、非法值
//   - LoadOptions：缺省值、<log> 合法属性、非法属性、路径穿越、XML 异常
//   - SetRuntimeLevel / CurrentLevelName 运行时切换与恢复
// ============================================================================




using namespace testutil;



TEST_CASE("log_config: 级别解析与规范名称", "[unit][log]")
{
    spdlog::level::level_enum lv{};

    REQUIRE(gb::logcfg::ParseLevel("DEBUG", lv));
    REQUIRE(lv == spdlog::level::debug);
    REQUIRE(gb::logcfg::ParseLevel("  info ", lv));
    REQUIRE(lv == spdlog::level::info);
    REQUIRE(gb::logcfg::ParseLevel("warning", lv));
    REQUIRE(lv == spdlog::level::warn);
    REQUIRE(gb::logcfg::ParseLevel("ERR", lv));
    REQUIRE(lv == spdlog::level::err);
    REQUIRE(gb::logcfg::ParseLevel("critical", lv));
    REQUIRE(lv == spdlog::level::critical);
    REQUIRE(gb::logcfg::ParseLevel("off", lv));
    REQUIRE(lv == spdlog::level::off);

    REQUIRE_FALSE(gb::logcfg::ParseLevel("verbose", lv));
    REQUIRE_FALSE(gb::logcfg::ParseLevel("", lv));

    REQUIRE(gb::logcfg::LevelName(spdlog::level::trace) == "trace");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::debug) == "debug");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::info) == "info");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::warn) == "warn");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::err) == "error");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::critical) == "critical");
    REQUIRE(gb::logcfg::LevelName(spdlog::level::off) == "off");
}

TEST_CASE("log_config: LoadOptions 缺省与合法配置", "[unit][log]")
{
    GbLogOptions opts;
    std::string  err;

    SECTION("config.yml 缺失时返回 false")
    {
        ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
        fix.Loader()->SetPaths(fix.Loader()->YmlPath() + ".missing", fix.Loader()->EnvPath());
        REQUIRE_FALSE(gb::logcfg::LoadOptions("", "login.log", opts, err));
        REQUIRE(err.find("加载配置失败") != std::string::npos);
    }

    SECTION("缺少 log 段时使用默认值")
    {
        std::string yml = MinimalConfigYml();
        const auto  a = yml.find("log:\n");
        const auto  b = yml.find("lua:\n", a);
        yml = yml.substr(0, a) + yml.substr(b);
        ConfigFixture fix(yml, MinimalEnv());
        REQUIRE(gb::logcfg::LoadOptions("", "gateway.log", opts, err));
        REQUIRE(opts.file_path == "logs/gateway.log");
        REQUIRE(opts.level == "info");
    }

    SECTION("读取全部合法属性")
    {
        std::string yml = MinimalConfigYml();
        const auto  a = yml.find("log:\n");
        const auto  b = yml.find("lua:\n", a);
        yml = yml.substr(0, a) +
              "log:\n  level: DEBUG\n  dir: logs/\n  file: login.log\n"
              "  console: false\n  async: 0\n  max_size_mb: 50\n  max_files: 5\n" +
              yml.substr(b);
        ConfigFixture fix(yml, MinimalEnv());
        REQUIRE(gb::logcfg::LoadOptions("", "ignored.log", opts, err));
        REQUIRE(opts.level == "debug");
        REQUIRE(opts.file_path == "logs/login.log");
        REQUIRE_FALSE(opts.console);
        REQUIRE_FALSE(opts.async);
        REQUIRE(opts.max_size_bytes == 50ull * 1024ull * 1024ull);
        REQUIRE(opts.max_files == 5);
    }
}

TEST_CASE("log_config: LoadOptions 拒绝非法配置", "[unit][log]")
{
    GbLogOptions opts;
    std::string  err;

    auto expect_fail = [&](const std::string& log_block, const std::string& expect_substr) {
        std::string yml = MinimalConfigYml();
        const auto  a = yml.find("log:\n");
        const auto  b = yml.find("lua:\n", a);
        yml = yml.substr(0, a) + log_block + yml.substr(b);
        ConfigFixture fix(yml, MinimalEnv());
        err.clear();
        REQUIRE_FALSE(gb::logcfg::LoadOptions("", "login.log", opts, err));
        REQUIRE(err.find(expect_substr) != std::string::npos);
    };

    expect_fail("log:\n  level: verbose\n", "log.level");
    expect_fail("log:\n  console: maybe\n", "log.console");
    expect_fail("log:\n  async: maybe\n", "log.async");
    expect_fail("log:\n  max_size_mb: 0\n", "log.max_size_mb");
    expect_fail("log:\n  max_files: 101\n", "log.max_files");
    expect_fail("log:\n  file: ../escape.log\n", "log.file");
    expect_fail("log:\n  file: a/b.log\n", "log.file");
    expect_fail("log:\n  dir: ../logs\n", "log.dir");
}

TEST_CASE("log_config: 统一日志路径规则", "[unit][log]")
{
    CHECK(gb::logcfg::BuildLogFilePath("logs", "game", 2, "20261226_173000")
          == "logs/game/game2_20261226_173000.log");
    CHECK(gb::logcfg::BuildLogFilePath("D:/work_space/gb_server/logs/", "gateway", 1, "20261226_173000")
          == "D:/work_space/gb_server/logs/gateway/gateway1_20261226_173000.log");
    // 服务名不允许路径穿越，非法字符一律替换为下划线
    CHECK(gb::logcfg::BuildLogFilePath("logs", "../evil", 1, "s") == "logs/___evil/___evil1_s.log");
    CHECK(gb::logcfg::BuildLogFilePath("", "db", 3, "t") == "db/db3_t.log");

    const std::string stamp = gb::logcfg::MakeLogStamp();
    REQUIRE(stamp.size() == 15); // YYYYMMDD_HHMMSS
    CHECK(stamp[8] == '_');
}

TEST_CASE("log_config: 运行时切换日志级别", "[unit][log]")
{
    const std::string original = gb::logcfg::CurrentLevelName();
    REQUIRE_FALSE(original.empty());

    std::string err;
    REQUIRE(gb::logcfg::SetRuntimeLevel("debug", err));
    REQUIRE(gb::logcfg::CurrentLevelName() == "debug");

    err.clear();
    REQUIRE_FALSE(gb::logcfg::SetRuntimeLevel("verbose", err));
    REQUIRE(err.find("无效的日志级别") != std::string::npos);
    REQUIRE(gb::logcfg::CurrentLevelName() == "debug");

    // 恢复原始级别，避免影响同进程其他用例
    REQUIRE(gb::logcfg::SetRuntimeLevel(original, err));
    REQUIRE(gb::logcfg::CurrentLevelName() == original);
}
