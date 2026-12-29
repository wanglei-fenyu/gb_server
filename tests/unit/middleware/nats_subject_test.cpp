#include <cstdint>
#include <map>
#include <utility>
#include <set>
#include <vector>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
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
#include <yaml-cpp/yaml.h>
#include <filesystem>
#include <string>

import gb.contracts;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/nats_subject_test.cpp — NATS subject 命名规范单测
//
// 直接读取 tests/fixtures/nats_subjects.yml（与 Go msgids 单测共用同一份契约）：
//   - 合法用例：构造器输出必须等于 expected，解析回读字段一致
//   - 队列名：<svc>-svc 与 Go SVC_NATS_QUEUE 默认值对齐
//   - 非法用例：构造器返回空串（不产生歧义 subject）
// ============================================================================




using namespace gb::nats;

namespace
{

std::filesystem::path FixturePath()
{
    const std::filesystem::path root = testutil::ProjectRoot();
    const auto candidate = root / "tests" / "fixtures" / "nats_subjects.yml";
    if (std::filesystem::exists(candidate))
        return candidate;
    return std::filesystem::current_path() / "tests" / "fixtures" / "nats_subjects.yml";
}

std::string Build(const YAML::Node& n)
{
    const std::string kind    = n["kind"].as<std::string>();
    const std::string service = n["service"] ? n["service"].as<std::string>() : "";
    const int         group   = n["group"] ? n["group"].as<int>() : 0;
    const int         inst    = n["instance"] ? n["instance"].as<int>() : 0;
    const std::string action  = n["action"] ? n["action"].as<std::string>() : "";

    if (kind == "fixed")
        return Fixed(service, group, inst, action);
    if (kind == "any")
        return Any(service, action);
    if (kind == "instance")
        return Instance(service, action, inst);
    if (kind == "broadcast")
        return Broadcast(service, action);
    if (kind == "group_broadcast")
        return GroupBroadcast(service, group, action);
    if (kind == "group_all_broadcast")
        return GroupAllBroadcast(group, action);
    return {};
}

/// 订阅端通配 subject 的构造器分派（subscribes 段）。
std::string BuildSubscribe(const YAML::Node& n)
{
    const std::string kind    = n["kind"].as<std::string>();
    const std::string service = n["service"] ? n["service"].as<std::string>() : "";
    const std::string action  = n["action"] ? n["action"].as<std::string>() : "";

    if (kind == "action")
        return ActionSubscribe(service, action);
    if (kind == "all")
        return AllSubscribe(service);
    return {};
}

SubjectKind KindFromName(const std::string& name)
{
    if (name == "fixed") return SubjectKind::Fixed;
    if (name == "any") return SubjectKind::Any;
    if (name == "instance") return SubjectKind::Instance;
    if (name == "broadcast") return SubjectKind::Broadcast;
    if (name == "group_broadcast") return SubjectKind::GroupBroadcast;
    if (name == "group_all_broadcast") return SubjectKind::GroupAllBroadcast;
    return SubjectKind::Unknown;
}

} // namespace

TEST_CASE("nats subject builders match shared fixture", "[unit][nats]")
{
    const YAML::Node root = YAML::LoadFile(FixturePath().string());
    REQUIRE(root["subjects"]);

    for (const auto& n : root["subjects"])
    {
        const std::string kind     = n["kind"].as<std::string>();
        const std::string expected = n["expected"].as<std::string>();
        const std::string got      = Build(n);
        INFO("fixture entry: " << kind << " -> " << expected);
        CHECK(got == expected);
        CHECK_FALSE(got.empty());

        const ParsedSubject parsed = Parse("win_dev." + got);
        CHECK(parsed.kind == KindFromName(kind));
        if (n["service"])
        {
            CHECK(parsed.service == n["service"].as<std::string>());
            CHECK(parsed.action == n["action"].as<std::string>());
        }
        if (n["group"])
            CHECK(parsed.group == n["group"].as<int>());
        if (n["instance"])
            CHECK(parsed.instance == n["instance"].as<int>());
    }

    for (const auto& n : root["queues"])
    {
        const std::string service  = n["service"].as<std::string>();
        const std::string expected = n["expected"].as<std::string>();
        CHECK(QueueName(service) == expected);
    }

    for (const auto& n : root["subscribes"])
    {
        const std::string expected = n["expected"].as<std::string>();
        INFO("subscribe fixture entry: " << expected);
        CHECK(BuildSubscribe(n) == expected);
        // 通配 subject 只能订阅，Parse（发布侧）必须不认识它。
        CHECK(Parse("win_dev." + expected).kind == SubjectKind::Unknown);
    }

    for (const auto& n : root["invalid"])
    {
        const std::string reason = n["reason"].as<std::string>();
        INFO("invalid fixture case: " << reason);
        CHECK(Build(n).empty());
    }
}

TEST_CASE("nats subject prefix and helpers", "[unit][nats]")
{
    CHECK(InstancePrefix("game", 1, 3) == "game.1.3");
    CHECK(InstancePrefix("game", 0, 3).empty());
    CHECK(InstancePrefix("game", 1, 0).empty());
    CHECK(InstancePrefix("group", 1, 3).empty());
    CHECK(Fixed("game", 1, 3, "").empty());
    CHECK(QueueName("").empty());
    CHECK(QueueName("group").empty());
    CHECK(IsReservedToken("broadcast"));
    CHECK(IsReservedToken("group"));
    CHECK(IsReservedToken("all"));
    CHECK_FALSE(IsReservedToken("game"));
    CHECK_FALSE(IsReservedToken("instance"));
    CHECK(IsValidTokenPath("player.login"));
    CHECK_FALSE(IsValidTokenPath("player..login"));
    CHECK_FALSE(IsValidTokenPath("player.*"));
    CHECK_FALSE(IsValidTokenPath("player.>"));
    CHECK_FALSE(IsValidTokenPath("req.2"));
    CHECK(Instance("db", "req", 2) == "db.req.2");
    CHECK(Instance("mail", "cmd.send", 1) == "mail.cmd.send.1");
    CHECK(Instance("db", "req", 0).empty());
    CHECK(Instance("db", "req", 101).empty());
    CHECK(ActionSubscribe("db", "req") == "db.req.*");
    CHECK(ActionSubscribe("mail", "cmd.send") == "mail.cmd.send.*");
    CHECK(ActionSubscribe("db", "req.2").empty());
    CHECK(AllSubscribe("db") == "db.>");
    CHECK(AllSubscribe("group").empty());
    CHECK(Parse("win_dev.game.1.3.player.login").kind == SubjectKind::Fixed);
    // 实例前缀必须带 action 才能解析为固定实例（路由表只存前缀，不参与解析）
    CHECK(Parse("win_dev.game.1.3").kind == SubjectKind::Unknown);
    CHECK(Parse("win_dev.db.req").kind == SubjectKind::Any);
    CHECK(Parse("win_dev.db.2024.report").kind == SubjectKind::Unknown);
    CHECK(Parse("win_dev.db.req.101").kind == SubjectKind::Unknown);
    CHECK(Parse("win_dev.db.req.2").kind == SubjectKind::Instance);
    CHECK(Parse("win_dev.db.req.2").instance == 2);
    CHECK(Parse("win_dev.db.req.2").action == "req");
    CHECK(Parse("win_dev.mail.cmd.send.1").kind == SubjectKind::Instance);
    CHECK(Parse("win_dev.mail.cmd.send.1").action == "cmd.send");
    CHECK(Parse("win_dev.db.req.*").kind == SubjectKind::Unknown);
    CHECK(Parse("win_dev.db.>").kind == SubjectKind::Unknown);
    CHECK(Parse("win_dev.game.1.broadcast.evt").kind == SubjectKind::GroupBroadcast);
    CHECK(Parse("win_dev.group.1.broadcast.evt").kind == SubjectKind::GroupAllBroadcast);
    // 首段必须是合法集群名（纯数字 / 大写 / 保留词均非法）
    CHECK(Parse("2024.db.req").kind == SubjectKind::Unknown);
    CHECK(Parse("Win_dev.db.req").kind == SubjectKind::Unknown);
    CHECK(Parse("broadcast.db.req").kind == SubjectKind::Unknown);
    CHECK(Parse("db.req").kind == SubjectKind::Unknown);
    CHECK(ScenePlayerOfflineSubject(1) == "scene.1.broadcast.player.offline");
    CHECK(ScenePlayerOfflineSubject(0).empty());
    CHECK(ScenePlayerOfflineSubscribeSubject(1) == "scene.1.broadcast.player.offline");
    CHECK(ScenePlayerOfflineSubscribeSubject(0) == "scene.*.broadcast.player.offline");
    CHECK(ScenePlayerOfflineSubscribeSubject(-1) == "scene.*.broadcast.player.offline");
}
