// ============================================================================
// tests/unit/config_validate_test.cpp — 配置解析/校验单元测试
//
// 覆盖：
//   - strutil::parse_port / parse_int 严格解析（范围、空白、非法字符）
//   - AppTypeMgr::TryGetServerIpPort（config.yml 端口表 / 端点缺失 / 配置非法）
// ============================================================================
#include "common/test_common.h"

#include "app/types.h"
#include "common/config_fixture.h"
#include "misc/util_string.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

using namespace testutil;



TEST_CASE("config: AppTypeMgr 从 config.yml 端口表读取端点", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    std::string   err;
    REQUIRE(fix.Load(err));

    std::pair<std::string, std::string> ep;
    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_LOGIN, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(ep.first == "127.0.0.1");
    REQUIRE(ep.second == "11300");

    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_LOGIN, gb::config::EndpointKind::Http, ep, err));
    REQUIRE(ep.second == "20300");

    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_DB_MGR, gb::config::EndpointKind::Http, ep, err));
    REQUIRE(ep.second == "20000");

    REQUIRE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_GATEWAY, gb::config::EndpointKind::Admin, ep, err));
    REQUIRE(ep.second == "30700");
}

TEST_CASE("config: 端点缺失时明确报错", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    std::string   err;
    REQUIRE(fix.Load(err));

    std::pair<std::string, std::string> ep;
    // APP_GAME=16 未在 service_types 登记
    REQUIRE_FALSE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_GAME, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(err.find("未找到端点") != std::string::npos);
    REQUIRE(ep.first.empty());
    // 实例号不在 instances 表里
    std::string ip;
    uint16_t    port = 0;
    REQUIRE_FALSE(gb::config::ConfigLoader::Instance()->GetEndpoint(
        8, gb::config::EndpointKind::Tcp, 9, ip, port, err)); // 超出 kMaxInstanceId=100
}

TEST_CASE("config: yml 缺失时明确报错", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    fix.Loader()->SetPaths(fix.Loader()->YmlPath() + ".missing", fix.Loader()->EnvPath());
    std::pair<std::string, std::string> ep;
    std::string                         err;
    REQUIRE_FALSE(AppTypeMgr::Instance()->TryGetServerIpPort(
        APP_LOGIN, gb::config::EndpointKind::Tcp, ep, err));
    REQUIRE(err.find("加载配置失败") != std::string::npos);
    REQUIRE(ep.first.empty());
}
