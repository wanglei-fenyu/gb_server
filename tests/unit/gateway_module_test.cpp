// ============================================================================
// tests/unit/gateway_module_test.cpp — gateway_server 纯逻辑模块单测
//
// 覆盖：SessionTable（会话绑定/心跳超时）、PendingReplyTable（等待表）、
//       ForwardRouter（黑名单 → 段位查表 → 会话绑定/同组校验）。
// 时间全部由调用方传入，不启动网络 / NATS / etcd。
// ============================================================================
#include "common/test_common.h"

#include "gateway_route.h"
#include "gateway_state.h"

#include "network/router/message_catalog.h"
#include "misc/runtime_config.h"
#include "app/types.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>

using namespace gb::gateway;

namespace
{

struct TmpYml
{
    std::filesystem::path path;
    explicit TmpYml(const std::string& content)
    {
        path = std::filesystem::temp_directory_path() /
               ("gb_gw_catalog_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".yml");
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    }
    ~TmpYml() { std::error_code ec; std::filesystem::remove(path, ec); }
};

const char* kCatalogYml = R"(message_stride: 10000
protected: [10]
messages:
  - { segment: 0, index: 10, name: ping,      proto: Ping,          transport: internal }
  - { segment: 4, index: 1,  name: game_msg,  proto: ClientMessage, transport: tcp,  app: game, group_scoped: true }
  - { segment: 5, index: 1,  name: scene_msg, proto: ClientMessage, transport: tcp,  app: scene, group_scoped: true }
  - { segment: 6, index: 1,  name: mail_send, proto: MailSend,      transport: nats, app: mail, subject: mail.cmd.send }
  - { segment: 7, index: 1,  name: chat_msg,  proto: ChatMessage,   transport: nats, app: chat, subject: chat.cmd.message }
)";

std::shared_ptr<gb::net::MessageCatalog> MakeCatalog(const TmpYml& tmp)
{
    auto cat = std::make_shared<gb::net::MessageCatalog>();
    std::string err;
    if (!cat->Load(tmp.path.string(), err))
        return nullptr;
    return cat;
}

std::map<int, gb::config::RouteRule> MakeRoutes()
{
    std::map<int, gb::config::RouteRule> routes;
    gb::config::RouteRule game;
    game.segment = 4; game.app_type = APP_GAME; game.name = "game";
    game.transport = "tcp"; game.group_scoped = true;
    routes[4] = game;

    gb::config::RouteRule scene;
    scene.segment = 5; scene.app_type = APP_SCENE; scene.name = "scene";
    scene.transport = "tcp"; scene.group_scoped = true;
    routes[5] = scene;

    gb::config::RouteRule mail;
    mail.segment = 6; mail.app_type = APP_MAIL; mail.name = "mail";
    mail.transport = "nats"; mail.subject = "mail.cmd.send";
    routes[6] = mail;

    gb::config::RouteRule chat;
    chat.segment = 7; chat.app_type = APP_CHAT; chat.name = "chat";
    chat.transport = "nats"; chat.subject = "chat.cmd.message";
    routes[7] = chat;
    return routes;
}

/// 单测用轻量会话句柄：只构造 asio 对象，不启动 IO、不连接。
gb::SessionPtr FakeSession()
{
    static gb::IoService ios;
    static gb::Endpoint  ep;
    return std::make_shared<gb::Session>(gb::NET_TYPE::NT_SERVER, ios, ep);
}

ClientSession MakeSession(uint64_t pid, int group = 1, int inst = 1, int64_t now = 1000)
{
    ClientSession s;
    s.player_id      = pid;
    s.group          = group;
    s.game_instance  = inst;
    s.epoch          = 7;
    s.session        = FakeSession();
    s.last_active_ms  = now;
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// SessionTable
// ---------------------------------------------------------------------------
TEST_CASE("gateway SessionTable bind/find/unbind", "[unit][gateway]")
{
    SessionTable t;
    std::string err;
    CHECK(t.Size() == 0);
    CHECK_FALSE(t.IsBound(1001));
    CHECK_FALSE(t.Unbind(1001));
    CHECK_FALSE(t.Touch(1001, 2000));

    ClientSession bad = MakeSession(0);
    CHECK_FALSE(t.Bind(bad, err));
    bad = MakeSession(1001);
    bad.session.reset();
    CHECK_FALSE(t.Bind(bad, err));

    CHECK(t.Bind(MakeSession(1001), err));
    REQUIRE(t.Find(1001) != nullptr);
    CHECK(t.Find(1001)->group == 1);
    CHECK(t.Find(1001)->game_instance == 1);
    CHECK(t.Find(1001)->epoch == 7);
    CHECK(t.Find(1001)->last_active_ms == 1000);
    CHECK(t.IsBound(1001));

    // 顶号：同 player_id 覆盖
    auto newer = MakeSession(1001, 2, 3, 5000);
    newer.epoch = 9;
    CHECK(t.Bind(newer, err));
    CHECK(t.Size() == 1);
    CHECK(t.Find(1001)->group == 2);
    CHECK(t.Find(1001)->epoch == 9);

    CHECK(t.UnbindBySession(t.Find(1001)->session));
    CHECK_FALSE(t.IsBound(1001));
    CHECK_FALSE(t.UnbindBySession(FakeSession()));
}

TEST_CASE("gateway SessionTable heartbeat touch / miss / idle", "[unit][gateway]")
{
    SessionTable t;
    HeartbeatPolicy p;
    p.interval_sec = 10;      // 10000ms
    p.miss = 3;
    p.idle_timeout_sec = 45;   // 45000ms
    std::string err;
    REQUIRE(t.Bind(MakeSession(1001, 1, 1, 0), err));

    CHECK(t.Touch(1001, 5000));
    CHECK(t.Find(1001)->last_active_ms == 5000);

    CHECK(t.TickMiss(6000, p).empty());       // 1s 内
    CHECK(t.Find(1001)->miss_count == 0);
    CHECK(t.TickMiss(16000, p).empty());     // 11s → 1 次漏报
    CHECK(t.Find(1001)->miss_count == 1);
    CHECK(t.TickMiss(16001, p).empty());     // 仍 >10s → 2 次
    CHECK(t.Find(1001)->miss_count == 2);
    const auto kicked = t.TickMiss(16002, p);
    REQUIRE(kicked.size() == 1);
    CHECK(kicked[0] == 1001);
    CHECK(t.Size() == 0);

    // idle 超时独立路径
    REQUIRE(t.Bind(MakeSession(1002, 1, 1, 0), err));
    CHECK(t.Expire(44000, p).empty());
    const auto expired = t.Expire(46000, p);
    REQUIRE(expired.size() == 1);
    CHECK(expired[0] == 1002);
}

// ---------------------------------------------------------------------------
// PendingReplyTable
// ---------------------------------------------------------------------------
TEST_CASE("gateway PendingReplyTable add/take/expire", "[unit][gateway]")
{
    PendingReplyTable t;
    auto s = FakeSession();
    PendingReply out;

    CHECK_FALSE(t.Add(1, nullptr, 1, 0));
    CHECK(t.Add(1, s, 11, 1000));
    CHECK(t.Size() == 1);
    CHECK(t.Add(1, FakeSession(), 12, 1000));  // 覆盖同 sequence

    REQUIRE(t.Take(1, out));
    CHECK(out.client == s);
    CHECK(out.client_sequence == 12);
    CHECK(out.created_ms == 1000);
    CHECK_FALSE(t.Take(1, out));
    CHECK(t.Size() == 0);

    CHECK(t.Add(2, s, 2, 0));
    CHECK(t.Add(3, s, 3, 29999));
    CHECK(t.Expire(30000, 30000) == 1);       // seq=2 过期，seq=3 还在
    CHECK(t.Size() == 1);
    CHECK(t.Take(3, out));
}

// ---------------------------------------------------------------------------
// ForwardRouter
// ---------------------------------------------------------------------------
TEST_CASE("gateway ForwardRouter internal / tcp / nats", "[unit][gateway]")
{
    TmpYml tmp(kCatalogYml);
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);
    ForwardRouter router(cat, MakeRoutes());

    // 段 0：进程内
    auto d = router.Decide(10, false);
    CHECK(d.kind == ForwardKind::Local);
    CHECK(d.segment == 0);
    CHECK(d.reason == "internal segment");

    // 段 4：TCP 专线段必须绑定
    d = router.Decide(40001, false);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "session not bound");
    d = router.Decide(40001, true);
    CHECK(d.kind == ForwardKind::TcpGame);
    CHECK(d.app_type == APP_GAME);
    CHECK(d.group_scoped);

    // 段 5：scene 专线
    d = router.Decide(50001, true);
    CHECK(d.kind == ForwardKind::TcpScene);
    CHECK(d.app_type == APP_SCENE);
    CHECK(router.Decide(50001, false).kind == ForwardKind::Drop);

    // 段 6/7：NATS 旁路，不限组
    d = router.Decide(60001, false);
    CHECK(d.kind == ForwardKind::Nats);
    CHECK(d.subject == "mail.cmd.send");
    CHECK_FALSE(d.group_scoped);
    d = router.Decide(70001, false);
    CHECK(d.kind == ForwardKind::Nats);
    CHECK(d.subject == "chat.cmd.message");

    // 未登记段位
    d = router.Decide(80001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "segment not registered");
}

TEST_CASE("gateway ForwardRouter blacklist has highest priority", "[unit][gateway]")
{
    TmpYml tmp(kCatalogYml);
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);
    ForwardRouter router(cat, MakeRoutes());

    std::string err;
    REQUIRE(cat->ApplyBlacklist({40001}, {6}, err));
    auto d = router.Decide(40001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "blacklisted");
    d = router.Decide(60001, false);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "blacklisted");

    // protected 的心跳不受影响
    d = router.Decide(10, false);
    CHECK(d.kind == ForwardKind::Local);
    REQUIRE_FALSE(cat->ApplyBlacklist({10}, {}, err));   // protected 禁止拉黑
    CHECK(err.find("protected") != std::string::npos);
}

TEST_CASE("gateway ForwardRouter config error branches", "[unit][gateway]")
{
    TmpYml tmp(kCatalogYml);
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);

    auto routes = MakeRoutes();
    routes[6].subject.clear();                 // nats 缺 subject
    routes[7].transport = "grpc";             // 不支持的 transport
    routes[4].app_type = 99;                   // tcp 目标不支持
    ForwardRouter router(cat, routes);

    CHECK(router.Decide(60001, false).reason == "nats subject missing");
    CHECK(router.Decide(70001, false).reason == "unsupported transport: grpc");
    auto d = router.Decide(40001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "tcp target not supported");

    ForwardRouter no_catalog(nullptr, MakeRoutes());
    CHECK(no_catalog.Decide(40001, true).reason == "catalog not loaded");
}

TEST_CASE("gateway ForwardKindName / IsInternalSegment", "[unit][gateway]")
{
    CHECK(std::string(ForwardKindName(ForwardKind::Drop)) == "drop");
    CHECK(std::string(ForwardKindName(ForwardKind::Local)) == "local");
    CHECK(std::string(ForwardKindName(ForwardKind::TcpGame)) == "tcp_game");
    CHECK(std::string(ForwardKindName(ForwardKind::TcpScene)) == "tcp_scene");
    CHECK(std::string(ForwardKindName(ForwardKind::Nats)) == "nats");
    CHECK(ForwardRouter::IsInternalSegment(0));
    CHECK(ForwardRouter::IsInternalSegment(3));
    CHECK_FALSE(ForwardRouter::IsInternalSegment(4));
    CHECK_FALSE(ForwardRouter::IsInternalSegment(-1));
}

// ---------------------------------------------------------------------------
// 会话索引与离线取出（gate 检测断线后按会话找到所属分片 Worker）
// ---------------------------------------------------------------------------
TEST_CASE("gateway SessionDirectory bind/take/unbind and rebind", "[unit][gateway]")
{
    SessionDirectory dir;
    auto s1 = FakeSession();
    auto s2 = FakeSession();
    auto s3 = FakeSession();

    // 非法入参忽略
    dir.Bind(0, s1.get(), 1);
    dir.Bind(1001, nullptr, 1);
    CHECK(dir.Size() == 0);

    dir.Bind(1001, s1.get(), 1);
    dir.Bind(1002, s2.get(), 2);
    CHECK(dir.Size() == 2);

    // 按会话取出路由信息并移除
    uint64_t pid = 0;
    size_t   wi  = 0;
    REQUIRE(dir.TakeBySession(s1.get(), pid, wi));
    CHECK(pid == 1001);
    CHECK(wi == 1);
    CHECK(dir.Size() == 1);
    CHECK_FALSE(dir.TakeBySession(s1.get(), pid, wi)); // 已移除
    CHECK_FALSE(dir.TakeBySession(nullptr, pid, wi));

    // 玩家重绑（顶号）：旧会话条目被替换，旧连接关闭时不会误报离线
    dir.Bind(1002, s3.get(), 3);
    CHECK(dir.Size() == 1);
    CHECK_FALSE(dir.TakeBySession(s2.get(), pid, wi));
    REQUIRE(dir.TakeBySession(s3.get(), pid, wi));
    CHECK(pid == 1002);
    CHECK(wi == 3);

    // 按玩家解绑：不影响新会话（先绑定再解绑旧玩家语义）
    dir.Bind(1001, s1.get(), 1);
    dir.Unbind(1001);
    CHECK_FALSE(dir.TakeBySession(s1.get(), pid, wi));
    dir.Unbind(1001); // 幂等
    CHECK(dir.Size() == 0);

    // 同一会话重新绑定到新玩家：旧玩家映射同步清理，旧玩家解绑不会误删新绑定
    dir.Bind(1001, s1.get(), 1);
    dir.Bind(1002, s1.get(), 2);
    dir.Unbind(1001);
    REQUIRE(dir.TakeBySession(s1.get(), pid, wi));
    CHECK(pid == 1002);
    CHECK(wi == 2);
    CHECK(dir.Size() == 0);

    // UnbindBySession 只移除与该会话匹配的绑定：旧会话不能解绑顶号后的新会话
    dir.Bind(1001, s1.get(), 1);
    dir.Bind(1001, s2.get(), 2);       // 顶号：s2 覆盖 s1
    dir.UnbindBySession(s1.get());     // 旧连接关闭晚到的解绑
    REQUIRE(dir.Size() == 1);
    REQUIRE(dir.TakeBySession(s2.get(), pid, wi));
    CHECK(pid == 1001);
    CHECK(wi == 2);
    dir.UnbindBySession(nullptr);
    dir.UnbindBySession(s1.get());
    CHECK(dir.Size() == 0);
}

TEST_CASE("gateway SessionTable Take/TakeMissed/TakeExpired carry session info", "[unit][gateway]")
{
    SessionTable t;
    std::string err;
    auto s = FakeSession();
    ClientSession cs = MakeSession(1001);
    cs.session = s;
    REQUIRE(t.Bind(cs, err));

    ClientSession out;
    CHECK_FALSE(t.Take(9999, out));
    REQUIRE(t.Take(1001, out));
    CHECK(out.player_id == 1001);
    CHECK(out.session == s);
    CHECK(t.Size() == 0);

    // 心跳超时取出完整会话（离线通知需要 game_instance/epoch/session）
    HeartbeatPolicy p;
    p.interval_sec = 10;
    p.miss = 2;
    p.idle_timeout_sec = 45;
    ClientSession a = MakeSession(2001, 1, 3, 0);
    a.epoch = 11;
    REQUIRE(t.Bind(a, err));
    CHECK(t.TakeMissed(10001, p).empty());
    const auto missed = t.TakeMissed(10002, p);
    REQUIRE(missed.size() == 1);
    CHECK(missed[0].player_id == 2001);
    CHECK(missed[0].game_instance == 3);
    CHECK(missed[0].epoch == 11);
    CHECK(missed[0].session != nullptr);
    CHECK(t.Size() == 0);

    ClientSession b = MakeSession(2002, 1, 2, 0);
    REQUIRE(t.Bind(b, err));
    CHECK(t.TakeExpired(45000, p).empty());
    const auto expired = t.TakeExpired(45001, p);
    REQUIRE(expired.size() == 1);
    CHECK(expired[0].player_id == 2002);
    CHECK(expired[0].game_instance == 2);
    CHECK(t.Size() == 0);
}
