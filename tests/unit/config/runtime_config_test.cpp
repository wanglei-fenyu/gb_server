#include <map>
#include <utility>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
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
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>
#include <cstdint>

import gb.contracts;
import gb.test.common;

// ============================================================================
// tests/unit/config/runtime_config_test.cpp — 配置段结构化读取单测
// （分组不再写在 config.yml：由 game/gateway 的 -g/-w 启动参数声明，db 从 etcd 聚合）
//
// 覆盖：
//   - 各结构段解析、worker 范围校验、service_types 的 name → app_type 反查
//   - 清单即唯一事实源：MessageCatalog::ValidateRoutes 清单自校验（各写歪分支）
//   - 真实 resource/config/config.yml + message_ids.yml 必须通过启动校验
// ============================================================================



using gb::config::LoadRuntimeConfig;
using gb::config::RuntimeConfig;
using gb::net::MessageCatalog;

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

const char* kServiceTypes = R"(service_types:
  2: { name: game }
  3: { name: scene }
  6: { name: mail }
  7: { name: chat }
)";

const char* kYml = R"(service_types:
  2: { name: game }
  3: { name: scene }
  6: { name: mail }
  7: { name: chat }
virtual_nodes: 64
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

const char* kIds = R"(message_stride: 10000
protected: [10]
messages:
  - { segment: 0, index: 10, name: ping, proto: Ping, transport: internal }
  - { segment: 4, index: 1, name: game_msg, proto: ClientMessage, transport: tcp, app: game, group_scoped: true }
  - { segment: 7, index: 1, name: chat_msg, proto: ChatMessage, transport: nats, app: chat, subject: chat.cmd.message }
)";

std::filesystem::path RepoRoot()
{
    // 目录重组后路径层级可变，统一用公共模块 gb.test.common 的仓库根
    return testutil::ProjectRoot();
}

/// 用一对临时 yml 构造 (RuntimeConfig, MessageCatalog)，err 返回失败原因。
bool MakePair(TmpYml& cfg_file, TmpYml& ids_file,
              RuntimeConfig& cfg, MessageCatalog& cat, std::string& err)
{
    return LoadRuntimeConfig(cfg_file.path.string(), cfg, err) &&
           cat.Load(ids_file.path.string(), err);
}

} // namespace

TEST_CASE("runtime_config 解析全部配置段", "[unit]")
{
    TmpYml tmp(kYml);
    RuntimeConfig cfg;
    std::string err;
    REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));

    REQUIRE(cfg.virtual_nodes == 64);

    // 段位路由不再有第二份表，只剩 service_types 的 name → app_type 反查
    REQUIRE(cfg.app_type_by_name.size() == 4);
    REQUIRE(cfg.AppTypeOf("game") == 2);
    REQUIRE(cfg.AppTypeOf("chat") == 7);
    REQUIRE(cfg.AppTypeOf("ghost") == 0);
    REQUIRE(cfg.ServiceNames() == std::set<std::string>{"game", "scene", "mail", "chat"});

    REQUIRE(cfg.blacklist.types.count(40012) == 1);
    REQUIRE(cfg.blacklist.segments.count(5) == 1);
    REQUIRE(cfg.heartbeat.client_interval_sec == 10);
    REQUIRE(cfg.heartbeat.miss == 3);
    REQUIRE(cfg.heartbeat.ka_idle_sec == 30);
    REQUIRE(cfg.heartbeat.ka_count == 3);
    REQUIRE(cfg.player_route.key_prefix == "player_route:");
    REQUIRE(cfg.player_route.capacity_per_game == 1000);
    REQUIRE(RuntimeConfig::GameSubject(2, 1) == "gb.game.2.1");
}

TEST_CASE("runtime_config 不再要求 groups 段（分组由 -g/-w 声明）", "[unit]")
{
    TmpYml plain{std::string(kServiceTypes)};
    RuntimeConfig cfg;
    std::string err;
    REQUIRE(LoadRuntimeConfig(plain.path.string(), cfg, err));

    TmpYml legacy(std::string(kServiceTypes) +
                  "groups:\n  1: { weight: 1, game: [1], gateway: [1] }\n");
    REQUIRE(LoadRuntimeConfig(legacy.path.string(), cfg, err));
}

TEST_CASE("runtime_config: app_type 由 service_types 反查", "[unit]")
{
    SECTION("服务名换了键，app_type 自动跟着变")
    {
        TmpYml tmp("service_types:\n  9: { name: game }\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.AppTypeOf("game") == 9);
    }
    SECTION("缺 service_types 也能加载，反查表为空")
    {
        TmpYml tmp("virtual_nodes: 32\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.app_type_by_name.empty());
        REQUIRE(cfg.virtual_nodes == 32);
    }
}

TEST_CASE("runtime_config 校验失败分支与遗留键忽略", "[unit]")
{
    SECTION("旧 message_routes 段残留被忽略，路由以清单为准")
    {
        TmpYml tmp(std::string(kServiceTypes) +
                   "message_routes: {4: {name: game, transport: tcp}}\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.AppTypeOf("game") == 2);
    }
    SECTION("message_stride 不再是 config.yml 的配置项（由 message_ids.yml 唯一提供）")
    {
        TmpYml tmp(std::string(kServiceTypes) + "message_stride: 1\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
    }
    SECTION("heartbeat 参数非法")
    {
        TmpYml tmp(std::string(kServiceTypes) +
                   "heartbeat: {client: {interval_sec: 10, miss: 0, idle_timeout_sec: 5}}\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
    }
}

TEST_CASE("runtime_config worker 段按服务配置逻辑 Worker 数", "[unit]")
{
    const std::string base(kServiceTypes);

    SECTION("缺省每服务 1 个")
    {
        TmpYml tmp(base);
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.workers.empty());
        REQUIRE(cfg.WorkerCountOf("db") == 1);
        REQUIRE(cfg.WorkerCountOf("game") == 1);
        REQUIRE(cfg.WorkerCountOf("scene") == 1);
        REQUIRE(cfg.WorkerCountOf("gateway") == 1);
    }
    SECTION("按服务名解析 1..64")
    {
        TmpYml tmp(base + "worker:\n  db: 2\n  game: 4\n  scene: 1\n  gateway: 64\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.workers.size() == 4);
        REQUIRE(cfg.WorkerCountOf("db") == 2);
        REQUIRE(cfg.WorkerCountOf("game") == 4);
        REQUIRE(cfg.WorkerCountOf("scene") == 1);
        REQUIRE(cfg.WorkerCountOf("gateway") == 64);
        REQUIRE(cfg.WorkerCountOf("login") == 1);
    }
    SECTION("非法数量(<=0 / >64 / 非整数)拒绝加载")
    {
        for (const char* bad : {"0", "-1", "65", "many"})
        {
            const std::string yml = base + "worker:\n  game: " + bad + "\n";
            TmpYml tmp(yml);
            RuntimeConfig cfg;
            std::string err;
            REQUIRE_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
            REQUIRE(err.find("worker.game") != std::string::npos);
        }
    }
}

TEST_CASE("清单自校验: 字段完整且同段位一致时通过", "[unit]")
{
    TmpYml cfg_file(kYml);
    TmpYml ids_file(kIds);
    RuntimeConfig cfg;
    MessageCatalog cat;
    std::string err;
    REQUIRE(MakePair(cfg_file, ids_file, cfg, cat, err));
    REQUIRE(cat.ValidateRoutes(cfg.ServiceNames(), err));
}

TEST_CASE("清单自校验: 任一字段写歪都启动失败", "[unit]")
{
    struct Case
    {
        const char* name;
        std::string ids_yml;
        std::string want_err;
    };
    const std::vector<Case> cases = {
        {"transport 非法", R"(message_stride: 10000
messages:
  - { segment: 7, index: 1, name: chat_msg, transport: grpc, app: chat, subject: chat.cmd.message }
)", "transport"},
        {"缺 app", R"(message_stride: 10000
messages:
  - { segment: 4, index: 1, name: game_msg, transport: tcp, group_scoped: true }
)", "app"},
        {"nats 缺 subject", R"(message_stride: 10000
messages:
  - { segment: 7, index: 1, name: chat_msg, transport: nats, app: chat }
)", "subject"},
        {"app 未在 service_types 登记", R"(message_stride: 10000
messages:
  - { segment: 7, index: 1, name: chat_msg, transport: nats, app: ghost, subject: ghost.cmd }
)", "service_types"},
        {"同段位规则不一致", R"(message_stride: 10000
messages:
  - { segment: 7, index: 1, name: chat_a, transport: nats, app: chat, subject: chat.cmd.message }
  - { segment: 7, index: 2, name: chat_b, transport: nats, app: chat, subject: chat.cmd.other }
)", "不一致"},
    };

    for (const auto& c : cases)
    {
        INFO("case: " << c.name);
        TmpYml cfg_file(kYml);
        TmpYml ids_file(c.ids_yml);
        RuntimeConfig cfg;
        MessageCatalog cat;
        std::string err;
        REQUIRE(MakePair(cfg_file, ids_file, cfg, cat, err));
        CHECK_FALSE(cat.ValidateRoutes(cfg.ServiceNames(), err));
        CHECK(err.find(c.want_err) != std::string::npos);
    }
}

TEST_CASE("清单自校验: 进程内段与 deprecated 墓碑不参与校验", "[unit]")
{
    const std::string ids = std::string(R"(message_stride: 10000
messages:
  - { segment: 0, index: 10, name: ping, proto: Ping, transport: internal }
  - { segment: 0, index: 20, name: auth_login, proto: LoginReq, transport: nats, app: db, subject: gb.auth.login }
  - { segment: 7, index: 1, name: chat_msg, proto: ChatMessage, transport: nats, app: chat, subject: chat.cmd.message }
  - { segment: 7, index: 2, name: legacy_chat, proto: ChatMessage, transport: nats, app: ghost, subject: ghost.subject, deprecated: true }
)");
    TmpYml cfg_file(kYml);
    TmpYml ids_file(ids);
    RuntimeConfig cfg;
    MessageCatalog cat;
    std::string err;
    REQUIRE(MakePair(cfg_file, ids_file, cfg, cat, err));
    REQUIRE(cat.ValidateRoutes(cfg.ServiceNames(), err));
}

TEST_CASE("清单自校验: 真实 resource/config 配置必须通过启动校验", "[unit]")
{
    const auto root = RepoRoot();
    const auto cfg_path = root / "resource" / "config" / "config.yml";
    const auto ids_path = root / "resource" / "config" / "message_ids.yml";
    REQUIRE(std::filesystem::exists(cfg_path));
    REQUIRE(std::filesystem::exists(ids_path));

    RuntimeConfig cfg;
    MessageCatalog cat;
    std::string err;
    REQUIRE(LoadRuntimeConfig(cfg_path.string(), cfg, err));
    REQUIRE(cat.Load(ids_path.string(), err));
    REQUIRE(cat.ValidateRoutes(cfg.ServiceNames(), err));
    // 仓库默认保留给 scene 的抢占式线程池配置（scene: 2），业务暂未投递任务；
    // 未列出的服务必须为 0（不启动），避免误把线程池铺到所有服务
    REQUIRE(cfg.ThreadPoolSizeOf("scene") == 2);
    REQUIRE(cfg.ThreadPoolSizeOf("game") == 0);
    REQUIRE(cfg.ThreadPoolSizeOf("gateway") == 0);
}

TEST_CASE("runtime_config thread_pool 按服务配置抢占式线程池", "[unit]")
{
    // 缺省 / 空 map = 所有服务都不启动
    {
        TmpYml tmp{std::string(kYml)};
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.ThreadPoolSizeOf("scene") == 0);
        REQUIRE(cfg.ThreadPoolSizeOf("game") == 0);
    }
    {
        TmpYml tmp(std::string(kYml) + "thread_pool: {}\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.ThreadPoolSizeOf("scene") == 0);
    }
    // 只给 scene 配：scene 生效，没写的 gateway / game 不启动
    {
        TmpYml tmp(std::string(kYml) + "thread_pool:\n  scene: 2\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.ThreadPoolSizeOf("scene") == 2);
        REQUIRE(cfg.ThreadPoolSizeOf("game") == 0);
        REQUIRE(cfg.ThreadPoolSizeOf("chat") == 0);
    }
    // 多个服务各自独立；写 0 等价于不启动
    {
        TmpYml tmp(std::string(kYml) + "thread_pool:\n  scene: 4\n  game: 1\n  chat: 0\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.ThreadPoolSizeOf("scene") == 4);
        REQUIRE(cfg.ThreadPoolSizeOf("game") == 1);
        REQUIRE(cfg.ThreadPoolSizeOf("chat") == 0);
        REQUIRE(cfg.thread_pool_sizes.size() == 3);
    }
    // 合法范围 0..64
    for (int n : {1, 8, 64})
    {
        TmpYml tmp(std::string(kYml) + "thread_pool:\n  scene: " + std::to_string(n) + "\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(cfg.ThreadPoolSizeOf("scene") == n);
    }
    // 非法值 / 非整数直接启动失败，并报出「服务名」这个配置项
    for (const char* bad : {"-1", "65", "abc"})
    {
        TmpYml tmp(std::string(kYml) + "thread_pool:\n  scene: " + bad + "\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(err.find("thread_pool.scene") != std::string::npos);
    }
    // 服务名没在 service_types 登记（含旧的 thread_pool.size 写法）直接失败
    for (const char* name : {"unknown", "size"})
    {
        TmpYml tmp(std::string(kYml) + "thread_pool:\n  " + name + ": 2\n");
        RuntimeConfig cfg;
        std::string err;
        REQUIRE_FALSE(LoadRuntimeConfig(tmp.path.string(), cfg, err));
        REQUIRE(err.find("thread_pool." + std::string(name)) != std::string::npos);
        REQUIRE(err.find("service_types") != std::string::npos);
    }
}
