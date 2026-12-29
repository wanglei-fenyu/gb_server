#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <string_view>
#include <vector>
#include <set>
#include <asio.hpp>
#include <cstring>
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
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <cstdint>

import gb.base.misc;
import gb.contracts;
import gb.test.common;

// ============================================================================
// tests/unit/config/config_validate_test.cpp — 配置解析/校验单元测试
//
// 覆盖：
//   - strutil::parse_port / parse_int 严格解析（范围、空白、非法字符）
//   - AppTypeMgr::TryGetServerIpPort（config.yml 端口表 / 端点缺失 / 配置非法）
// ============================================================================



using namespace testutil;



TEST_CASE("config: AppTypeMgr 从 config.yml 端口表读取端点", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    std::string   err;
    REQUIRE(fix.Load(err));

    std::pair<std::string, std::string> ep;
    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_GATEWAY, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(ep.first == "127.0.0.1");
    REQUIRE(ep.second == "11400");

    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_DB, gb::config::EndpointKind::Http, ep, err));
    REQUIRE(ep.second == "20100");

    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_GATEWAY, gb::config::EndpointKind::Admin, ep, err));
    REQUIRE(ep.second == "30400");
}

TEST_CASE("config: 端点缺失时明确报错", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    std::string   err;
    REQUIRE(fix.Load(err));

    std::pair<std::string, std::string> ep;
    // APP_CHAT=7 只声明了 go_http，取 Tcp 端点应报错
    REQUIRE_FALSE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_CHAT, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(err.find("未找到端点") != std::string::npos);
    REQUIRE(ep.first.empty());
    // 实例号不在 instances 表里
    std::string ip;
    uint16_t    port = 0;
    REQUIRE_FALSE(gb::config::ConfigLoader::Instance()->GetEndpoint(
        APP_GATEWAY, gb::config::EndpointKind::Tcp, 9, ip, port, err));
}

TEST_CASE("config: yml 缺失时明确报错", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    fix.Loader()->SetPaths(fix.Loader()->YmlPath() + ".missing", fix.Loader()->EnvPath());
    std::pair<std::string, std::string> ep;
    std::string                         err;
    REQUIRE_FALSE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_GATEWAY, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(err.find("加载配置失败") != std::string::npos);
    REQUIRE(ep.first.empty());
}
