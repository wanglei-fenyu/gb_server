// ============================================================================
// tests/unit/runtime_config_test.cpp — 配置段结构化读取单测
// （分组不再写在 config.yml：由 game/gateway 的 -g/-w 启动参数声明，db 从 etcd 聚合）
// ============================================================================
#include "common/test_common.h"

#include "misc/runtime_config.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <string>

using gb::config::LoadRuntimeConfig;
using gb::config::RuntimeConfig;

namespace
{

struct TmpYml
{
    std::filesystem::path path;
    explicit TmpYml(const std::string& content)
    {
        path = std::filesystem::temp_directory_path() /
               ("gb_runtime_cfg_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yml");
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    }
    ~TmpYml() { std::error_code ec; std::filesystem::remove(path, ec); }
};

const char* kYml = R"(message_stride: 10000
virtual_nodes: 64
message_routes:
  4: { app_type: 2, name: game, transport: tcp, group_scoped: true }
  6: { app_type: 6, name: mail, transport: nats, group_scoped: false, subject: mail.cmd.send }
blacklist:
  types: [40012]
  segments: [5]
heartbeat:
  client: { interval_sec: 10, miss: 3, idle_timeout_sec: 45 }
  internal: { tcp_keepalive_idle_sec: 30, tcp_keepalive_interval_sec: 10, tcp_keepalive_count: 3 }
player_route:
  key_prefix: "player_route:"
  ttl_sec: 86400
  pick_strategy: "consistent_hash"
  load_report_interval_sec: 5
  capacity_per_game: 1000
)";

} // namespace

TEST_CASE("runtime_config 解析全部配置段", "[unit]")
{
    TmpYml tmp(kYml);
    RuntimeConfig cfg;
    std::string err;
    REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));

    CHECK(cfg.message_stride == 10000);
    CHECK(cfg.virtual_nodes == 64);

    const std::set<int> expected_segments{4, 6};
    CHECK(cfg.RegisteredSegments() == expected_segments);
    REQUIRE(cfg.routes.count(4) == 1);
    CHECK(cfg.routes[4].name == "game");
    CHECK(cfg.routes[4].transport == "tcp");
    CHECK(cfg.routes[4].group_scoped);
    CHECK(cfg.routes[6].subject == "mail.cmd.send");

    CHECK(cfg.blacklist.types.count(40012) == 1);
    CHECK(cfg.blacklist.segments.count(5) == 1);
    CHECK(cfg.heartbeat.client_interval_sec == 10);
    CHECK(cfg.heartbeat.miss == 3);
    CHECK(cfg.heartbeat.ka_idle_sec == 30);
    CHECK(cfg.heartbeat.ka_count == 3);
    CHECK(cfg.player_route.key_prefix == "player_route:");
    CHECK(cfg.player_route.capacity_per_game == 1000);
    CHECK(RuntimeConfig::GameSubject(2, 1) == "gb.game.2.1");
}

TEST_CASE("runtime_config 不再要求 groups 段（分组由 -g/-w 声明）", "[unit]")
{
    // 旧配置里残留 groups: 段也不影响加载（分组以 etcd 在线实例为准）。
    TmpYml plain("message_stride: 10000\n");
    RuntimeConfig cfg;
    std::string err;
    CHECK(LoadRuntimeConfig(plain.path.string(), cfg, err));

    TmpYml legacy("message_stride: 10000\ngroups:\n  1: { weight: 1, game: [1], gateway: [1] }\n");
    CHECK(LoadRuntimeConfig(legacy.path.string(), cfg, err));
}

TEST_CASE("runtime_config 校验失败分支", "[unit]")
{
    SECTION("nats 路由缺 subject")
    {
        TmpYml tmp("message_stride: 10000\nmessage_routes: {6: {app_type: 6, name: mail, transport: nats}}\n");
        RuntimeConfig cfg;
        std::string err;
        CHECK_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        CHECK(err.find("subject") != std::string::npos);
    }
    SECTION("stride 非法")
    {
        TmpYml tmp("message_stride: 1\n");
        RuntimeConfig cfg;
        std::string err;
        CHECK_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
    }
    SECTION("heartbeat 参数非法")
    {
        TmpYml tmp("message_stride: 10000\nheartbeat: {client: {interval_sec: 10, miss: 0, idle_timeout_sec: 5}}\n");
        RuntimeConfig cfg;
        std::string err;
        CHECK_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
    }
}

TEST_CASE("runtime_config worker 段按服务配置逻辑 Worker 数", "[unit]")
{
    const std::string base = "message_stride: 10000\n";

    SECTION("缺省每服务 1 个")
    {
        TmpYml tmp(base);
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        CHECK(cfg.workers.empty());
        CHECK(cfg.WorkerCountOf("db") == 1);
        CHECK(cfg.WorkerCountOf("game") == 1);
        CHECK(cfg.WorkerCountOf("scene") == 1);
        CHECK(cfg.WorkerCountOf("gateway") == 1);
    }
    SECTION("按服务名解析 1..64")
    {
        TmpYml tmp(base + "worker:\n  db: 2\n  game: 4\n  scene: 1\n  gateway: 64\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        CHECK(cfg.workers.size() == 4);
        CHECK(cfg.WorkerCountOf("db") == 2);
        CHECK(cfg.WorkerCountOf("game") == 4);
        CHECK(cfg.WorkerCountOf("scene") == 1);
        CHECK(cfg.WorkerCountOf("gateway") == 64);
        CHECK(cfg.WorkerCountOf("login") == 1); // 未配置的服务缺省 1
    }
    SECTION("非法数量(<=0 / >64 / 非整数)拒绝加载")
    {
        for (const char* bad : {"0", "-1", "65", "many"})
        {
            const std::string yml = base + "worker:\n  game: " + bad + "\n";
            TmpYml tmp(yml);
            RuntimeConfig cfg;
            std::string err;
            CHECK_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
            CHECK(err.find("worker.game") != std::string::npos);
        }
    }
}
