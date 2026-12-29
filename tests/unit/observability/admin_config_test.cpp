#include <cstdint>
#include <map>
#include <utility>
#include <set>
#include <vector>
#include <atomic>
#include <functional>
#include <memory>
#include <string_view>
#include <asio.hpp>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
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
#include <fstream>
#include <string>
#include <filesystem>

import gb.contracts;
import gb.runtime.admin;
import gb.test.common;

// ============================================================================
// tests/unit/observability/admin_config_test.cpp — admin HTTP 配置加载与校验单元测试
//
// 覆盖 gb::ops::LoadAdminConfig（统一 ConfigLoader + config.yml + .env）：
//   - yml 缺失 / 缺 ${KEY} / 端口冲突
//   - service_types 未声明 admin 基准 → enabled=false 且不算错误
//   - token 缺失 / 过短 / file:PATH secrets 通道
//   - bind_ip 为空
// ============================================================================



using namespace testutil;

namespace
{

const std::string kValidToken = "0123456789abcdef"; // 16 字符

std::string Replace(std::string s, const std::string& from, const std::string& to)
{
    const auto pos = s.find(from);
    if (pos != std::string::npos)
        s.replace(pos, from.size(), to);
    return s;
}

std::string YmlWithoutAdminBase()
{
    return "cluster: \"win_dev\"\n"
           "bind_ip: \"${GB_BIND_IP}\"\n"
           "port_stride: 100\n"
           "port_bases:\n  tcp: 11000\n"
           "service_types:\n  4: { name: gateway, kinds: [tcp] }\n"
           "instances:\n  gateway: [1]\n"
           "admin:\n  token: \"${GB_ADMIN_TOKEN}\"\n";
}

} // namespace

TEST_CASE("admin_config: 配置加载与端口表异常", "[unit][admin]")
{
    gb::ops::AdminEndpointConfig cfg;
    std::string                   err;

    SECTION("config.yml 不存在")
    {
        ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
        fix.Loader()->SetPaths(fix.Loader()->YmlPath() + ".missing", fix.Loader()->EnvPath());
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("加载配置失败") != std::string::npos);
    }

    SECTION("${KEY} 未定义")
    {
        ConfigFixture fix(MinimalConfigYml(), "GB_CLUSTER=win_dev\nGB_BIND_IP=127.0.0.1\n");
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("config.yml:") != std::string::npos);
        REQUIRE(err.find("${GB_ADMIN_TOKEN}") != std::string::npos);
    }

    SECTION("端口冲突")
    {
        ConfigFixture fix(
            "cluster: \"win_dev\"\n"
            "bind_ip: \"${GB_BIND_IP}\"\n"
            "port_stride: 100\n"
            "port_bases:\n  admin: 30000\n"
            "service_types:\n"
            "  4: { name: gateway, kinds: [admin] }\n"
            "instances:\n  gateway: [1, 1]\n"
            "admin:\n  token: \"${GB_ADMIN_TOKEN}\"\n",
            "GB_BIND_IP=127.0.0.1\nGB_ADMIN_TOKEN=" + kValidToken + "\n");
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("端口冲突") != std::string::npos);
    }
}

TEST_CASE("admin_config: 未配置 admin 基准时关闭功能", "[unit][admin]")
{
    ConfigFixture fix(YmlWithoutAdminBase(), "GB_BIND_IP=127.0.0.1\nGB_ADMIN_TOKEN=" + kValidToken + "\n");
    gb::ops::AdminEndpointConfig cfg;
    cfg.enabled = true; // 验证输出会被重置
    std::string err;
    REQUIRE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
    REQUIRE(err.empty());
    REQUIRE_FALSE(cfg.enabled);
}

TEST_CASE("admin_config: token 必须存在且足够长", "[unit][admin]")
{
    gb::ops::AdminEndpointConfig cfg;
    std::string                   err;

    SECTION("缺少 admin.token 段")
    {
        ConfigFixture fix("cluster: \"win_dev\"\n"
                          "bind_ip: \"${GB_BIND_IP}\"\n"
                          "port_stride: 100\n"
                          "port_bases:\n  admin: 30000\n"
                          "service_types:\n  4: { name: gateway, kinds: [admin] }\n"
                          "instances:\n  gateway: [1]\n",
                          "GB_BIND_IP=127.0.0.1\n");
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("admin.token") != std::string::npos);
    }

    SECTION("token 为空")
    {
        ConfigFixture fix(MinimalConfigYml(),
            Replace(MinimalEnv(), "GB_ADMIN_TOKEN=0123456789abcdef", "GB_ADMIN_TOKEN="));
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("admin.token") != std::string::npos);
    }

    SECTION("token 过短")
    {
        ConfigFixture fix(MinimalConfigYml(),
            Replace(MinimalEnv(), "GB_ADMIN_TOKEN=0123456789abcdef", "GB_ADMIN_TOKEN=short"));
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("长度不足") != std::string::npos);
    }

    SECTION("bind_ip 为空")
    {
        ConfigFixture fix(MinimalConfigYml(),
            Replace(MinimalEnv(), "GB_BIND_IP=127.0.0.1", "GB_BIND_IP="));
        REQUIRE_FALSE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
        REQUIRE(err.find("bind_ip") != std::string::npos);
    }
}

TEST_CASE("admin_config: 合法配置（.env 注入）", "[unit][admin]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    gb::ops::AdminEndpointConfig cfg;
    std::string                   err;
    REQUIRE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
    REQUIRE(err.empty());
    REQUIRE(cfg.enabled);
    REQUIRE(cfg.ip == "127.0.0.1");
    REQUIRE(cfg.port == 30400);
    REQUIRE(cfg.token == kValidToken);
}

TEST_CASE("admin_config: file:PATH secrets 通道", "[unit][admin]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    const auto secret = std::filesystem::temp_directory_path() / "gb_admin_token_secret.txt";
    {
        std::ofstream ofs(secret, std::ios::binary | std::ios::trunc);
        ofs << "file-based-token-123456";
    }
    std::string yml = MinimalConfigYml();
    const auto  pos = yml.find("  token: \"${GB_ADMIN_TOKEN}\"");
    REQUIRE(pos != std::string::npos);
    yml.replace(pos, std::string("  token: \"${GB_ADMIN_TOKEN}\"").size(),
                "  token: \"file:" + secret.generic_string() + "\"");
    fix.WriteYml(yml);

    gb::ops::AdminEndpointConfig cfg;
    std::string                   err;
    REQUIRE(gb::ops::LoadAdminConfig(APP_GATEWAY, cfg, err));
    REQUIRE(cfg.enabled);
    REQUIRE(cfg.token == "file-based-token-123456");
    std::error_code ec;
    std::filesystem::remove(secret, ec);
}
