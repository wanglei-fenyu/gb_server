#include <map>
#include <string_view>
#include <vector>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <set>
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
#include <cstdlib>
#include <string>
#include <utility>
#include <cstdint>

import gb.base.config;
import gb.base.misc;
import gb.contracts;
import gb.test.common;

// ============================================================================
// tests/unit/config/config_loader_test.cpp — 统一配置加载器单元测试
//
// 覆盖：
//   - .env 解析规则与「进程 env 优先、.env 兜底」
//   - config.yml 的 ${KEY} 展开 / 递归展开 / 缺 key fail-fast
//   - 端口 = port_bases[kind] + app_type * port_stride + (instance_id - 1)
//   - 端口全局唯一、未知 app_type 的 fail-fast
//   - 类型化读取（GetString / GetInt / GetBool / GetPort）
// ============================================================================



using namespace testutil;

namespace
{

#if defined(_WIN32)
void PutEnv(const char* name, const char* value) { _putenv_s(name, value ? value : ""); }
#else
void PutEnv(const char* name, const char* value)
{
    if (value) setenv(name, value, 1);
    else       unsetenv(name);
}
#endif

struct ScopedProcessEnv
{
    std::string name;
    ScopedProcessEnv(std::string n, const char* value) : name(std::move(n))
    {
        PutEnv(name.c_str(), value);
    }
    ~ScopedProcessEnv() { PutEnv(name.c_str(), nullptr); }
};

} // namespace

TEST_CASE("config_loader: .env 解析规则", "[unit][config]")
{
    gb::config::EnvMap m;
    std::string        err;
    REQUIRE(gb::config::ParseEnvText(
        "# comment\n"
        "\n"
        "export GB_A=1\n"
        "GB_B = \"two words\" # trailing\n"
        "GB_C='single'\n"
        "GB_EMPTY=\n",
        m, err));
    REQUIRE(m["GB_A"] == "1");
    REQUIRE(m["GB_B"] == "two words");
    REQUIRE(m["GB_C"] == "single");
    REQUIRE(m["GB_EMPTY"] == "");

    REQUIRE_FALSE(gb::config::ParseEnvText("BAD KEY=x\n", m, err));
    REQUIRE(err.find("KEY 非法") != std::string::npos);
    REQUIRE_FALSE(gb::config::ParseEnvText("NOEQUALS\n", m, err));
    REQUIRE(err.find("缺少 '='") != std::string::npos);
    REQUIRE_FALSE(gb::config::ParseEnvText("GB_X=\"unclosed\n", m, err));
    REQUIRE(err.find("引号未闭合") != std::string::npos);
}

TEST_CASE("config_loader: 进程环境变量优先于 .env", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    ScopedProcessEnv proc("GB_ADMIN_TOKEN", "from-process-env");
    ScopedProcessEnv extra("GB_PG_HOST", "10.0.0.99");

    std::string err;
    REQUIRE(fix.Load(err));

    std::string token;
    REQUIRE(fix.Loader()->GetString("admin.token", token, err));
    REQUIRE(token == "from-process-env"); // 进程 env 覆盖 .env
    std::string host;
    REQUIRE(fix.Loader()->GetString("pgsql.host", host, err));
    REQUIRE(host == "10.0.0.99");
    std::string out;
    REQUIRE(fix.Loader()->LookupEnv("GB_ADMIN_TOKEN", out));
    REQUIRE(out == "from-process-env");
    // 未注入的键仍从 .env 兜底
    std::string pwd;
    REQUIRE(fix.Loader()->GetString("pgsql.password", pwd, err));
    REQUIRE(pwd == "pg-test-secret");
}

TEST_CASE("config_loader: .env 兜底（无进程 env 覆盖）", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());

    std::string err;
    REQUIRE(fix.Load(err));
    std::string ip;
    REQUIRE(fix.Loader()->GetString("bind_ip", ip, err));
    REQUIRE(ip == "127.0.0.1");
    std::string token;
    REQUIRE(fix.Loader()->GetString("admin.token", token, err));
    REQUIRE(token == "0123456789abcdef");
}

TEST_CASE("config_loader: 缺 key fail-fast 并报出路径与键名", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), "GB_CLUSTER=win_dev\nGB_BIND_IP=127.0.0.1\n");
    std::string   err;
    REQUIRE_FALSE(fix.Load(err));
    REQUIRE(err.find("config.yml:") != std::string::npos);
    REQUIRE(err.find("admin.token") != std::string::npos);
    REQUIRE(err.find("${GB_ADMIN_TOKEN}") != std::string::npos);

    // 补齐后即可加载
    fix.WriteEnv(MinimalEnv());
    err.clear();
    REQUIRE(fix.Load(err));
}

TEST_CASE("config_loader: ${KEY} 递归展开", "[unit][config]")
{
    ConfigFixture fix(
        "cluster: \"win_dev\"\n"
        "bind_ip: \"${GB_BIND_IP}\"\n"
        "port_stride: 100\n"
        "port_bases:\n  tcp: 11000\n"
        "service_types:\n  4: { name: login, kinds: [tcp] }\n"
        "instances:\n  login: [1]\n"
        "chain: \"${OUTER}\"\n",
        "GB_BIND_IP=127.0.0.1\nOUTER=\"${INNER}-suffix\"\nINNER=deep\n");
    std::string err;
    REQUIRE(fix.Load(err));
    std::string v;
    REQUIRE(fix.Loader()->GetString("chain", v, err));
    REQUIRE(v == "deep-suffix");
}

TEST_CASE("config_loader: 可选端点探测不把未声明类别当错误", "[unit][config]")
{
    ConfigFixture fix(
        "cluster: \"win_dev\"\n"
        "bind_ip: \"${GB_BIND_IP}\"\n"
        "port_stride: 100\n"
        "port_bases:\n  tcp: 11000\n  http: 20000\n  admin: 30000\n"
        "service_types:\n"
        "  1: { name: db,   kinds: [tcp, http, admin] }\n"
        "  2: { name: game, kinds: [tcp, admin] }\n"
        "instances:\n  db: [1]\n  game: [1]\n",
        "GB_BIND_IP=127.0.0.1\n");
    std::string err;
    REQUIRE(fix.Load(err));
    auto* loader = fix.Loader();

    REQUIRE(loader->HasEndpointKind(APP_DB, gb::config::EndpointKind::Http));
    REQUIRE(loader->HasEndpointKind(APP_DB, gb::config::EndpointKind::Admin));
    REQUIRE(loader->HasEndpointKind(APP_GAME, gb::config::EndpointKind::Tcp));
    REQUIRE(loader->HasEndpointKind(APP_GAME, gb::config::EndpointKind::Admin));
    // game 未声明 http：探测返回 false，且不产生「未找到端点」错误日志路径
    REQUIRE_FALSE(loader->HasEndpointKind(APP_GAME, gb::config::EndpointKind::Http));
    REQUIRE_FALSE(loader->HasEndpointKind(APP_GAME, gb::config::EndpointKind::GoHttp));
}

TEST_CASE("config_loader: 端口 = 类型块 + 实例号", "[unit][config]")
{
    ConfigFixture fix(
        MinimalConfigYml().substr(0, MinimalConfigYml().find("instances:")) +
        "instances:\n"
        "  gateway:  [1, 2, 3]\n"
        "  scene:    [1, 2]\n"
        "  login:    [1]\n"
        "  chat:     [1, 2]\n"
        "admin:\n  token: \"${GB_ADMIN_TOKEN}\"\n",
        MinimalEnv());
    std::string err;
    REQUIRE(fix.Load(err));

    auto* loader = fix.Loader();
    std::string ip;
    uint16_t    port = 0;
    // gateway(app_type=4) → tcp 11400+, admin 30400+
    REQUIRE(loader->GetEndpoint(APP_GATEWAY, gb::config::EndpointKind::Tcp, 1, ip, port, err));
    REQUIRE(ip == "127.0.0.1");
    REQUIRE(port == 11400);
    REQUIRE(loader->GetEndpoint(APP_GATEWAY, gb::config::EndpointKind::Tcp, 3, ip, port, err));
    REQUIRE(port == 11402);
    REQUIRE(loader->GetEndpoint(APP_GATEWAY, gb::config::EndpointKind::Admin, 2, ip, port, err));
    REQUIRE(port == 30401);
    // scene(app_type=3) → tcp 11300+, admin 30300+；与 gateway 同类实例号不冲突
    REQUIRE(loader->GetEndpoint(APP_SCENE, gb::config::EndpointKind::Tcp, 1, ip, port, err));
    REQUIRE(port == 11300);
    REQUIRE(loader->GetEndpoint(APP_SCENE, gb::config::EndpointKind::Admin, 2, ip, port, err));
    REQUIRE(port == 30301);
    // login(app_type=5) → go_http 18500+；chat(app_type=7) → go_http 18700+
    REQUIRE(loader->GetEndpoint(APP_LOGIN, gb::config::EndpointKind::GoHttp, 1, ip, port, err));
    REQUIRE(port == 18500);
    REQUIRE(loader->GetEndpoint(APP_CHAT, gb::config::EndpointKind::GoHttp, 2, ip, port, err));
    REQUIRE(port == 18701);
}

TEST_CASE("config_loader: 端口冲突与未知服务 fail-fast", "[unit][config]")
{
    SECTION("端口冲突")
    {
        ConfigFixture fix(
            "cluster: \"win_dev\"\n"
            "bind_ip: \"${GB_BIND_IP}\"\n"
            "port_stride: 100\n"
            "port_bases:\n  tcp: 11000\n"
            "service_types:\n  4: { name: gateway, kinds: [tcp] }\n"
            "instances:\n  gateway: [1, 1]\n",
            "GB_BIND_IP=127.0.0.1\n");
        std::string err;
        REQUIRE_FALSE(fix.Load(err));
        REQUIRE(err.find("端口冲突") != std::string::npos);
    }
    SECTION("instances 出现未知服务")
    {
        ConfigFixture fix(
            "cluster: \"win_dev\"\n"
            "bind_ip: \"${GB_BIND_IP}\"\n"
            "port_stride: 100\n"
            "port_bases:\n  tcp: 11000\n"
            "service_types:\n  4: { name: gateway, kinds: [tcp] }\n"
            "instances:\n  ghost: [1]\n",
            "GB_BIND_IP=127.0.0.1\n");
        std::string err;
        REQUIRE_FALSE(fix.Load(err));
        REQUIRE(err.find("未在 service_types 中登记") != std::string::npos);
    }
    SECTION("未知 app_type 取端点")
    {
        ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
        std::string   err;
        REQUIRE(fix.Load(err));
        std::string ip;
        uint16_t    port = 0;
        REQUIRE_FALSE(fix.Loader()->GetEndpoint(8, gb::config::EndpointKind::Tcp, 1, ip, port, err));
        REQUIRE(err.find("未找到端点") != std::string::npos);
    }
}

TEST_CASE("config_loader: 类型化读取与非法值", "[unit][config]")
{
    ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
    std::string   err;
    REQUIRE(fix.Load(err));
    auto* loader = fix.Loader();

    std::string s;
    REQUIRE(loader->GetString("pgsql.database", s, err));
    REQUIRE(s == "mydb");
    REQUIRE_FALSE(loader->GetString("pgsql.nope", s, err));
    REQUIRE(err.find("缺少配置项") != std::string::npos);
    REQUIRE(loader->GetString("pgsql.nope", s, err, false));

    int n = 0;
    REQUIRE(loader->GetInt("session.ttl_sec", n, 60, 2592000, err));
    REQUIRE(n == 86400);
    bool b = false;
    REQUIRE(loader->GetBool("log.console", b, err));
    REQUIRE(b);
    uint16_t p = 0;
    REQUIRE(loader->GetPort("pgsql.port", p, err));
    REQUIRE(p == 5432);

    fix.WriteYml(MinimalConfigYml() + "extra:\n  n: \"not-an-int\"\n  p: \"70000\"\n");
    err.clear();
    REQUIRE(fix.Load(err));
    REQUIRE_FALSE(loader->GetInt("extra.n", n, 1, 100, err));
    REQUIRE(err.find("非法") != std::string::npos);
    REQUIRE_FALSE(loader->GetPort("extra.p", p, err));
    REQUIRE(err.find("非法") != std::string::npos);
}

TEST_CASE("config_loader: 监听地址与对外宣告地址分离", "[unit][config]")
{
    const std::string needle = "bind_ip: \"${GB_BIND_IP}\"\n";
    std::string       yml    = MinimalConfigYml();
    REQUIRE(yml.find(needle) != std::string::npos);
    yml.replace(yml.find(needle), needle.size(),
                needle + "advertise_ip: \"${GB_ADVERTISE_IP}\"\n");

    SECTION("bind_ip 通配 + 具体 advertise_ip：监听与端点表分离")
    {
        std::string env = MinimalEnv();
        const std::string bind = "GB_BIND_IP=127.0.0.1";
        env.replace(env.find(bind), bind.size(), "GB_BIND_IP=0.0.0.0");
        env += "GB_ADVERTISE_IP=192.168.31.124\n";

        ConfigFixture fix(yml, env);
        std::string   err;
        REQUIRE(fix.Load(err));
        auto* loader = fix.Loader();
        REQUIRE(loader->BindIp() == "0.0.0.0");
        REQUIRE(loader->AdvertiseIp() == "192.168.31.124");

        std::string ip;
        uint16_t    port = 0;
        REQUIRE(loader->GetEndpoint(APP_GATEWAY, gb::config::EndpointKind::Tcp, 1, ip, port, err));
        REQUIRE(ip == "192.168.31.124");
        REQUIRE(port == 11400);
        REQUIRE_FALSE(loader->Endpoints().empty());
        for (const auto& e : loader->Endpoints())
            REQUIRE(e.ip == "192.168.31.124");
    }

    SECTION("未配置 advertise_ip 时回退 bind_ip")
    {
        ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
        std::string   err;
        REQUIRE(fix.Load(err));
        REQUIRE(fix.Loader()->BindIp() == "127.0.0.1");
        REQUIRE(fix.Loader()->AdvertiseIp() == "127.0.0.1");
    }

    SECTION("advertise_ip 为通配地址时 fail-fast")
    {
        ConfigFixture fix(yml, MinimalEnv() + "GB_ADVERTISE_IP=0.0.0.0\n");
        std::string   err;
        REQUIRE_FALSE(fix.Load(err));
        REQUIRE(err.find("advertise_ip") != std::string::npos);
        REQUIRE(err.find("GB_ADVERTISE_IP") != std::string::npos);
    }
}

TEST_CASE("config_loader: 集群标识校验与五件套前缀 helper", "[unit][config]")
{
    SECTION("正常加载并暴露 Cluster() 与 helper")
    {
        ConfigFixture fix(MinimalConfigYml(), MinimalEnv());
        std::string   err;
        REQUIRE(fix.Load(err));
        REQUIRE(fix.Loader()->Cluster() == "win_dev");
        REQUIRE(gb::config::ClusterName() == "win_dev");
        REQUIRE(gb::config::ClusterSubject("db.req") == "win_dev.db.req");
        REQUIRE(gb::config::ClusterSubject("_INBOX.abc") == "_INBOX.abc");
        REQUIRE(gb::config::ClusterSubject("") == "");
        REQUIRE(gb::config::ClusterQueue("db-svc") == "win_dev-db-svc");
        REQUIRE(gb::config::ClusterQueue("") == "");
        REQUIRE(gb::config::ClusterScoped("player_route:") == "win_dev:player_route:");
        REQUIRE(gb::config::ClusterScoped("game", '_') == "win_dev_game");
    }

    SECTION("非法集群名在加载时 fail-fast")
    {
        for (const char* bad : {"", "Win_dev", "1abc", "win-dev", "win.dev", "win dev",
                                "broadcast", "group", "all", "abcdefghijklmnopqrstuvwxyz012345"})
        {
            std::string yml = MinimalConfigYml();
            const std::string needle = "cluster: \"${GB_CLUSTER}\"";
            yml.replace(yml.find(needle), needle.size(),
                        std::string("cluster: \"") + bad + "\"");
            ConfigFixture fix(yml, MinimalEnv());
            std::string   err;
            INFO("bad cluster: " << bad);
            REQUIRE_FALSE(fix.Load(err));
            REQUIRE(err.find("cluster") != std::string::npos);
        }
    }

    SECTION("缺少 cluster 配置项 fail-fast")
    {
        std::string yml = MinimalConfigYml();
        const std::string line = "cluster: \"${GB_CLUSTER}\"\n";
        yml.erase(yml.find(line), line.size());
        ConfigFixture fix(yml, MinimalEnv());
        std::string   err;
        REQUIRE_FALSE(fix.Load(err));
        REQUIRE(err.find("cluster") != std::string::npos);
    }
}
