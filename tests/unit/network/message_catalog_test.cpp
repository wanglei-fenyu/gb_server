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
// tests/unit/network/message_catalog_test.cpp — 消息编号清单加载 / 校验 / 黑名单单测
//
// 自造最小 yml，覆盖：编号公式与查询、重复编号、index 越界、protected 未登记、
// 段位登记校验、黑名单优先级与 protected 保护。不依赖 ConfigLoader / 网络。
// ============================================================================



using gb::net::MessageCatalog;

namespace
{

struct TmpYml
{
    std::filesystem::path path;
    explicit TmpYml(const std::string& content)
    {
        path = std::filesystem::temp_directory_path() /
               ("gb_msg_catalog_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yml");
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    }
    ~TmpYml() { std::error_code ec; std::filesystem::remove(path, ec); }
};

const char* kBaseYml = R"(message_stride: 10000
protected: [10, 20]
messages:
  - { segment: 0, index: 10, name: ping, proto: Ping, transport: internal }
  - { segment: 0, index: 20, name: login, proto: LoginReq, transport: nats, app: db, subject: gb.auth.login }
  - { segment: 4, index: 1, name: game_msg, proto: ClientMessage, transport: tcp, app: game, group_scoped: true }
  - { segment: 7, index: 3, name: chat_msg, proto: ChatMessage, transport: nats, app: chat, subject: chat.cmd.message }
)";

} // namespace

TEST_CASE("message_catalog 加载与编号公式", "[unit]")
{
    TmpYml tmp(kBaseYml);
    MessageCatalog cat;
    std::string err;
    REQUIRE(cat.Load(tmp.path.string(), err));

    CHECK(cat.Stride() == 10000);
    CHECK(cat.Entries().size() == 4);

    const auto* ping = cat.Find(10);
    REQUIRE(ping != nullptr);
    CHECK(ping->name == "ping");
    CHECK(ping->segment == 0);
    CHECK(ping->index == 10);
    CHECK(ping->transport == "internal");

    const auto* game = cat.FindByName("game_msg");
    REQUIRE(game != nullptr);
    CHECK(game->type == 40001);
    CHECK(game->group_scoped);
    CHECK(game->app == "game");

    CHECK(cat.FindByName("chat_msg")->type == 70003);
    CHECK(cat.SegmentOf(40001) == 4);
    CHECK(cat.SegmentOf(70003) == 7);
    CHECK(cat.Find(99999) == nullptr);
    CHECK(cat.IsProtected(10));
    CHECK(cat.IsProtected(20));
    CHECK_FALSE(cat.IsProtected(40001));
}

TEST_CASE("message_catalog 段位路由自校验", "[unit]")
{
    TmpYml tmp(kBaseYml);
    MessageCatalog cat;
    std::string err;
    REQUIRE(cat.Load(tmp.path.string(), err));

    // 清单自身就是路由表：字段完整、同段位一致即通过
    REQUIRE(cat.ValidateRoutes({"game", "chat"}, err));
    // app 未在 service_types 登记 → 启动失败
    CHECK_FALSE(cat.ValidateRoutes({"game"}, err));
    CHECK(err.find("service_types") != std::string::npos);
    // known_apps 为空时只做字段/一致性自校验（纯 catalog 单测用）
    REQUIRE(cat.ValidateRoutes({}, err));
    // 进程内段上界调成 0 时，段 0 的 internal 条目也参与校验（transport 非法）
    CHECK_FALSE(cat.ValidateRoutes({"game", "chat", "db"}, err, 0));
    CHECK(err.find("transport") != std::string::npos);
}

TEST_CASE("message_catalog 段位路由写歪时启动失败", "[unit]")
{
    struct Case
    {
        const char* name;
        const char* yml;
        const char* want;
    };
    const std::vector<Case> cases = {
        {"transport 非法", R"(message_stride: 10000
messages:
  - { segment: 4, index: 1, name: a, transport: grpc, app: game }
)", "transport"},
        {"缺 app", R"(message_stride: 10000
messages:
  - { segment: 4, index: 1, name: a, transport: tcp }
)", "app"},
        {"nats 缺 subject", R"(message_stride: 10000
messages:
  - { segment: 6, index: 1, name: a, transport: nats, app: mail }
)", "subject"},
        {"direct 不能配 subject", R"(message_stride: 10000
messages:
  - { segment: 5, index: 1, name: a, transport: direct, app: scene, subject: gb.scene.req }
)", "subject"},
        {"同段位规则不一致", R"(message_stride: 10000
messages:
  - { segment: 6, index: 1, name: a, transport: nats, app: mail, subject: mail.cmd.send }
  - { segment: 6, index: 2, name: b, transport: nats, app: mail, subject: mail.cmd.other }
)", "不一致"},
        {"app 未登记", R"(message_stride: 10000
messages:
  - { segment: 6, index: 1, name: a, transport: nats, app: ghost, subject: ghost.cmd }
)", "service_types"},
    };
    for (const auto& c : cases)
    {
        INFO("case: " << c.name);
        TmpYml tmp(c.yml);
        MessageCatalog cat;
        std::string err;
        REQUIRE(cat.Load(tmp.path.string(), err));
        CHECK_FALSE(cat.ValidateRoutes({"game", "mail", "chat", "scene"}, err));
        CHECK(err.find(c.want) != std::string::npos);
    }
}

TEST_CASE("message_catalog direct 客户端直连段只登记编号", "[unit]")
{
    TmpYml tmp(R"(message_stride: 10000
messages:
  - { segment: 5, index: 1, name: scene_client_msg, proto: SceneClientMessage, transport: direct, app: scene }
  - { segment: 5, index: 2, name: scene_reply,       proto: SceneReply,         transport: direct, app: scene }
)");
    MessageCatalog cat;
    std::string err;
    REQUIRE(cat.Load(tmp.path.string(), err));
    REQUIRE(cat.ValidateRoutes({"scene"}, err));

    const gb::net::MessageEntry* e = cat.Find(50001);
    REQUIRE(e != nullptr);
    CHECK(e->transport == "direct");
    CHECK(e->app == "scene");
    CHECK(e->subject.empty());
}

TEST_CASE("message_catalog 进程内段与 deprecated 墓碑不参与路由校验", "[unit]")
{
    TmpYml tmp(R"(message_stride: 10000
messages:
  - { segment: 0, index: 10, name: ping, proto: Ping, transport: internal }
  - { segment: 0, index: 20, name: auth_login, proto: LoginReq, transport: nats, app: db, subject: gb.auth.login }
  - { segment: 7, index: 1, name: chat_msg, proto: ChatMessage, transport: nats, app: chat, subject: chat.cmd.message }
  - { segment: 7, index: 2, name: legacy_chat, proto: ChatMessage, transport: nats, app: ghost, subject: ghost.subject, deprecated: true }
)");
    MessageCatalog cat;
    std::string err;
    REQUIRE(cat.Load(tmp.path.string(), err));
    REQUIRE(cat.ValidateRoutes({"chat"}, err));
}

TEST_CASE("message_catalog 自校验失败分支", "[unit]")
{
    SECTION("重复编号")
    {
        TmpYml tmp(R"(message_stride: 10000
messages:
  - { segment: 4, index: 1, name: a, proto: A }
  - { segment: 4, index: 1, name: b, proto: B }
)");
        MessageCatalog cat;
        std::string err;
        CHECK_FALSE(cat.Load(tmp.path.string(), err));
        CHECK(err.find("重复") != std::string::npos);
    }
    SECTION("index 越界")
    {
        TmpYml tmp(R"(message_stride: 100
messages:
  - { segment: 4, index: 100, name: a, proto: A }
)");
        MessageCatalog cat;
        std::string err;
        CHECK_FALSE(cat.Load(tmp.path.string(), err));
        CHECK(err.find("越界") != std::string::npos);
    }
    SECTION("protected 未登记")
    {
        TmpYml tmp(R"(message_stride: 10000
protected: [10]
messages:
  - { segment: 0, index: 1, name: a, proto: A }
)");
        MessageCatalog cat;
        std::string err;
        CHECK_FALSE(cat.Load(tmp.path.string(), err));
        CHECK(err.find("protected") != std::string::npos);
    }
    SECTION("非法 stride 与缺少 messages")
    {
        TmpYml tmp("message_stride: 1\nmessages: []\n");
        MessageCatalog cat;
        std::string err;
        CHECK_FALSE(cat.Load(tmp.path.string(), err));
    }
}

TEST_CASE("message_catalog 黑名单与 protected 保护", "[unit]")
{
    TmpYml tmp(kBaseYml);
    MessageCatalog cat;
    std::string err;
    REQUIRE(cat.Load(tmp.path.string(), err));

    SECTION("单编号命中 protected 被拒")
    {
        CHECK_FALSE(cat.ApplyBlacklist({10}, {}, err));
        CHECK(err.find("protected") != std::string::npos);
    }
    SECTION("整段含 protected 编号被拒")
    {
        CHECK_FALSE(cat.ApplyBlacklist({}, {0}, err));
        CHECK(err.find("protected") != std::string::npos);
    }
    SECTION("普通编号与整段可拉黑，查询命中")
    {
        REQUIRE(cat.ApplyBlacklist({40001}, {7}, err));
        CHECK(cat.IsBlacklisted(40001));
        CHECK(cat.IsBlacklisted(70003));  // 整段 7
        CHECK_FALSE(cat.IsBlacklisted(10)); // protected 未被拉黑
        CHECK(cat.BlacklistedSegments().count(7) == 1);
    }
    SECTION("重新应用会覆盖旧黑名单")
    {
        REQUIRE(cat.ApplyBlacklist({40001}, {}, err));
        REQUIRE(cat.ApplyBlacklist({}, {}, err));
        CHECK_FALSE(cat.IsBlacklisted(40001));
    }
}
