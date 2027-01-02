#include <utility>
#include <asio.hpp>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <string.h>
#include <asio/error.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <climits>
#include <iostream>
#include <initializer_list>
#include <spdlog/spdlog.h>
#include <source_location>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <cstdint>
#include <cstddef>

import gb.contracts;
import gb.middleware.etcd;
import gb.net.base;
import gb.net.io;
import gb.server.gateway.core;
import gb.test.common;

// ============================================================================
// tests/unit/server/gateway_module_test.cpp — gateway_server 纯逻辑模块单测
//
// 覆盖：SessionTable（会话绑定/心跳超时）、PendingReplyTable（等待表）、
//       ForwardRouter（黑名单 → 按编号查清单 → 会话绑定/同组校验）、
//       GameLink 差异计算（game 发现结果 → 链路表增删改）。
// 时间全部由调用方传入，不启动网络 / NATS / etcd。
// ============================================================================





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
  - { segment: 5, index: 1,  name: scene_msg, proto: ClientMessage, transport: direct, app: scene }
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

/// service_types 的 name → APP_TYPE 反查表（清单里的 app 名换成数字用）。
std::map<std::string, int> MakeAppTypes()
{
    return {{"game", APP_GAME}, {"scene", APP_SCENE},
            {"mail", APP_MAIL}, {"chat", APP_CHAT}};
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
    newer.token = "session-token";
    CHECK(t.Bind(newer, err));
    CHECK(t.Size() == 1);
    CHECK(t.Find(1001)->group == 2);
    CHECK(t.Find(1001)->epoch == 9);
    CHECK(t.Find(1001)->token == "session-token");
    // 按连接反查绑定（mail/chat 鉴权用）
    CHECK(t.FindBySession(newer.session) == t.Find(1001));
    CHECK(t.FindBySession(FakeSession()) == nullptr);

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
    CHECK(t.TickMiss(15000, p).empty());     // 10s → 1 次漏报
    CHECK(t.Find(1001)->miss_count == 1);
    CHECK(t.TickMiss(25000, p).empty());     // 20s → 2 次漏报，同一 tick 重入不重复累加
    CHECK(t.Find(1001)->miss_count == 2);
    CHECK(t.TickMiss(25000, p).empty());
    CHECK(t.Find(1001)->miss_count == 2);
    CHECK(t.TickMiss(34999, p).empty());     // 距 last_active=5000 差 1ms 不足 30s，不踢
    const auto kicked = t.TickMiss(35000, p); // 满 3 个间隔未活跃（30s）→ 掉线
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
    auto s2 = FakeSession();
    PendingReply out;

    CHECK_FALSE(t.Add(1001, 1, nullptr, 1, 1, 0));
    CHECK_FALSE(t.Add(0, 1, s, 1, 1, 0));
    CHECK_FALSE(t.Add(1001, 1, s, 1, 0, 0));  // 无有效 game_instance 拒绝
    CHECK(t.Add(1001, 1, s, 11, 2, 1000));
    CHECK(t.Size() == 1);
    // 不同玩家同 sequence 互不覆盖（客户端 sequence 空间各自独立）
    CHECK(t.Add(1002, 1, s2, 12, 1, 1000));
    CHECK(t.Size() == 2);
    CHECK_FALSE(t.Take(1002, 11, out));
    // 同连接同 sequence 重发：覆盖旧等待项（game 目标可更新）
    CHECK(t.Add(1001, 1, s, 12, 1, 1000));
    // 不同连接不能覆盖同一 (player, sequence) 的等待项：原项仍归原连接
    CHECK_FALSE(t.Add(1001, 1, s2, 13, 1, 1000));

    REQUIRE(t.Take(1001, 1, out));
    CHECK(out.player_id == 1001);
    CHECK(out.client == s);
    CHECK(out.client_sequence == 12);
    CHECK(out.game_instance == 1);
    CHECK(out.created_ms == 1000);
    CHECK_FALSE(t.Take(1001, 1, out));
    REQUIRE(t.Take(1002, 1, out));
    CHECK(out.player_id == 1002);
    CHECK(out.game_instance == 1);
    CHECK(t.Size() == 0);

    CHECK(t.Add(1001, 2, s, 2, 1, 0));
    CHECK(t.Add(1001, 3, s, 3, 1, 29999));
    CHECK(t.Expire(30000, 30000) == 1);       // seq=2 过期，seq=3 还在
    CHECK(t.Size() == 1);
    CHECK(t.Take(1001, 3, out));
}

TEST_CASE("gateway PendingReplyTable PurgeBySession 清理顶号旧连接等待项", "[unit][gateway]")
{
    PendingReplyTable t;
    auto old_session = FakeSession();
    auto new_session = FakeSession();
    PendingReply out;

    REQUIRE(t.Add(1001, 1, old_session, 1, 1, 1000));
    REQUIRE(t.Add(1001, 2, old_session, 2, 1, 1000));
    REQUIRE(t.Add(1002, 1, new_session, 1, 1, 1000));
    CHECK(t.Size() == 3);

    // 顶号时清掉旧连接全部等待项；新连接与其它玩家的不受影响
    CHECK(t.PurgeBySession(old_session) == 2);
    CHECK(t.Size() == 1);
    CHECK_FALSE(t.Take(1001, 1, out));
    CHECK_FALSE(t.Take(1001, 2, out));
    REQUIRE(t.Take(1002, 1, out));
    CHECK(out.client == new_session);

    // 清理后新连接可以重新占用同一 (player, sequence)
    REQUIRE(t.Add(1001, 1, new_session, 7, 1, 2000));
    REQUIRE(t.Take(1001, 1, out));
    CHECK(out.client == new_session);
    CHECK(out.client_sequence == 7);

    // 空指针 / 不存在的连接是安全的空操作
    CHECK(t.PurgeBySession(nullptr) == 0);
    CHECK(t.PurgeBySession(FakeSession()) == 0);
}

TEST_CASE("gateway SessionTable 周期复核：只收集超时会话，MarkVerified 需匹配当前连接", "[unit][gateway]")
{
    SessionTable t;
    HeartbeatPolicy policy;
    policy.interval_sec = 10;
    policy.miss = 3;
    policy.idle_timeout_sec = 45;
    policy.verify_interval_sec = 20;

    ClientSession a = MakeSession(1001, 1, 1, 1000);
    a.token = "token-a";
    a.last_verified_ms = 1000;
    ClientSession b = MakeSession(1002, 1, 2, 1000);
    b.token = "token-b";
    b.last_verified_ms = 5000;
    ClientSession no_token = MakeSession(1003, 1, 3, 1000);
    no_token.token.clear();
    no_token.last_verified_ms = 0;

    std::string err;
    REQUIRE(t.Bind(a, err));
    REQUIRE(t.Bind(b, err));
    REQUIRE(t.Bind(no_token, err));

    const int64_t interval = static_cast<int64_t>(policy.verify_interval_sec) * 1000;
    auto stale = t.CollectStaleVerifications(21000, interval);
    REQUIRE(stale.size() == 1); // 1001 已 20s 未复核；1002 仅 16s；无 token 的会话不复核
    CHECK(stale[0].player_id == 1001);

    // 只有「当前绑定连接」才能刷新复核时间：旧连接指针不得改到新绑定
    auto other = FakeSession();
    CHECK_FALSE(t.MarkVerified(1001, other.get(), 21000));
    CHECK_FALSE(t.MarkVerified(9999, a.session.get(), 21000));
    REQUIRE(t.MarkVerified(1001, a.session.get(), 21000));
    CHECK(t.Find(1001)->last_verified_ms == 21000);
    CHECK(t.CollectStaleVerifications(21000, interval).empty());

    // 顶号后旧连接指针不能再标记新绑定
    ClientSession a_new = MakeSession(1001, 1, 1, 21000);
    a_new.token = "token-a2";
    a_new.last_verified_ms = 21000;
    REQUIRE(t.Bind(a_new, err));
    CHECK_FALSE(t.MarkVerified(1001, a.session.get(), 22000));
    CHECK(t.MarkVerified(1001, a_new.session.get(), 22000));
}

// ---------------------------------------------------------------------------
// ForwardRouter
// ---------------------------------------------------------------------------
TEST_CASE("gateway ForwardRouter internal / tcp / nats", "[unit][gateway]")
{
    TmpYml tmp(kCatalogYml);
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);
    ForwardRouter router(cat, MakeAppTypes());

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

    // 段 5：scene 由客户端 KCP 直连，gate 不转发（gate 与 scene 只走 NATS）
    d = router.Decide(50001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.app_type == APP_SCENE);
    CHECK(d.reason.find("direct scene") != std::string::npos);
    CHECK(d.reason.find("gate does not forward") != std::string::npos);
    CHECK(router.Decide(50001, false).kind == ForwardKind::Drop);

    // 段 6/7：NATS 旁路，不限组
    d = router.Decide(60001, false);
    CHECK(d.kind == ForwardKind::Nats);
    CHECK(d.subject == "mail.cmd.send");
    CHECK_FALSE(d.group_scoped);
    d = router.Decide(70001, false);
    CHECK(d.kind == ForwardKind::Nats);
    CHECK(d.subject == "chat.cmd.message");

    // 未登记编号（清单是唯一事实源，没登记就不转发）
    d = router.Decide(80001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "message not registered");
}

TEST_CASE("gateway ForwardRouter blacklist has highest priority", "[unit][gateway]")
{
    TmpYml tmp(kCatalogYml);
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);
    ForwardRouter router(cat, MakeAppTypes());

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

TEST_CASE("gateway ForwardRouter 清单写歪时的运行期防御", "[unit][gateway]")
{
    // 启动期 MessageCatalog::ValidateRoutes 会拦下这些配置，这里验证 Decide 仍有兜底。
    TmpYml tmp(R"(message_stride: 10000
protected: [10]
messages:
  - { segment: 0, index: 10, name: ping,      proto: Ping,          transport: internal }
  - { segment: 4, index: 1,  name: game_msg,  proto: ClientMessage, transport: tcp,  app: ghost, group_scoped: true }
  - { segment: 6, index: 1,  name: mail_send, proto: MailSend,      transport: nats, app: mail }
  - { segment: 7, index: 1,  name: chat_msg,  proto: ChatMessage,   transport: grpc, app: chat, subject: chat.cmd.message }
)");
    auto cat = MakeCatalog(tmp);
    REQUIRE(cat);
    ForwardRouter router(cat, MakeAppTypes());

    CHECK(router.Decide(60001, false).reason == "nats subject missing");
    CHECK(router.Decide(70001, false).reason == "unsupported transport: grpc");
    auto d = router.Decide(40001, true);
    CHECK(d.kind == ForwardKind::Drop);
    CHECK(d.reason == "tcp target not supported");

    ForwardRouter no_catalog(nullptr, MakeAppTypes());
    CHECK(no_catalog.Decide(40001, true).reason == "catalog not loaded");
}

TEST_CASE("gateway ForwardKindName / IsInternalSegment", "[unit][gateway]")
{
    CHECK(std::string(ForwardKindName(ForwardKind::Drop)) == "drop");
    CHECK(std::string(ForwardKindName(ForwardKind::Local)) == "local");
    CHECK(std::string(ForwardKindName(ForwardKind::TcpGame)) == "tcp_game");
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
    CHECK(t.TakeMissed(19999, p).empty());
    const auto missed = t.TakeMissed(20000, p);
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

TEST_CASE("gateway game_link_table 增删改差异", "[unit][gateway]")
{
    auto make = [](int instance, const std::string& addr) {
        return GameLink{instance, addr, (uint64_t{1} << 32) | static_cast<uint32_t>(instance)};
    };

    // 空表 → 发现两台 game：全部新增
    const std::vector<GameLink> empty;
    auto changes = DiffGameLinks(
        empty, {make(1, "192.168.31.186:11200"), make(2, "192.168.31.186:11201")});
    REQUIRE(changes.added.size() == 2);
    CHECK(changes.added[0].instance == 1);
    CHECK(changes.added[0].addr == "192.168.31.186:11200");
    CHECK(changes.changed.empty());
    CHECK(changes.removed.empty());

    // 相同期望表再同步：无变化
    const std::vector<GameLink> current = {make(1, "192.168.31.186:11200"),
                                           make(2, "192.168.31.186:11201")};
    changes = DiffGameLinks(current, current);
    CHECK(changes.added.empty());
    CHECK(changes.changed.empty());
    CHECK(changes.removed.empty());

    // game2 地址变化 + game3 新增 + game1 下线
    changes = DiffGameLinks(
        current, {make(2, "192.168.31.186:11301"), make(3, "192.168.31.186:11202")});
    REQUIRE(changes.added.size() == 1);
    CHECK(changes.added[0].instance == 3);
    REQUIRE(changes.changed.size() == 1);
    CHECK(changes.changed[0].instance == 2);
    CHECK(changes.changed[0].addr == "192.168.31.186:11301");
    REQUIRE(changes.removed.size() == 1);
    CHECK(changes.removed[0].instance == 1);

    // 非法期望项（实例号非法 / 空地址）被忽略；同实例重复项以最后一个为准
    changes = DiffGameLinks(empty, {GameLink{0, "x:1", 0}, GameLink{4, "", 4},
                                    make(5, "a:1"), make(5, "a:2")});
    REQUIRE(changes.added.size() == 1);
    CHECK(changes.added[0].instance == 5);
    CHECK(changes.added[0].addr == "a:2");
}

TEST_CASE("gateway etcd 组键事件驱动 game 链路同步", "[unit][gateway]")
{
    gb::RegistryCache cache;
    auto make_json = [](int instance, int group, const std::string& tcp) {
        gb::ServiceInstance in;
        in.service  = "game";
        in.app_type = 2;
        in.instance = instance;
        in.group    = group;
        in.tcp_addr = tcp;
        std::string out;
        REQUIRE(gb::EncodeServiceInstance(in, out));
        return out;
    };
    auto desired = [&]() {
        std::vector<GameLink> out;
        for (const auto& g : cache.HealthyGames(1))
            out.push_back(GameLink{g.instance, g.tcp_addr,
                                   (uint64_t{1} << 32) | static_cast<uint32_t>(g.instance)});
        return out;
    };

    std::vector<GameLink> links;
    // 组 1 注册 game1，组 2 的 game1 不混入
    cache.ApplyPut(gb::GroupKey("win_dev", 1, "game", 1), make_json(1, 1, "10.0.0.1:11200"));
    cache.ApplyPut(gb::GroupKey("win_dev", 2, "game", 1), make_json(1, 2, "10.0.0.9:11200"));
    auto c = DiffGameLinks(links, desired());
    REQUIRE(c.added.size() == 1);
    CHECK(c.added[0].addr == "10.0.0.1:11200");
    links = desired();

    // game2 加入
    cache.ApplyPut(gb::GroupKey("win_dev", 1, "game", 2), make_json(2, 1, "10.0.0.1:11201"));
    c = DiffGameLinks(links, desired());
    REQUIRE(c.added.size() == 1);
    CHECK(c.added[0].instance == 2);
    links = desired();

    // 负载更新导致同 key 重写（地址不变）：不产生变化
    cache.ApplyPut(gb::GroupKey("win_dev", 1, "game", 1), make_json(1, 1, "10.0.0.1:11200"));
    c = DiffGameLinks(links, desired());
    CHECK(c.added.empty());
    CHECK(c.changed.empty());
    CHECK(c.removed.empty());

    // 地址变化 → changed；game2 键删除 → removed
    cache.ApplyPut(gb::GroupKey("win_dev", 1, "game", 1), make_json(1, 1, "10.0.0.1:11210"));
    cache.ApplyDelete(gb::GroupKey("win_dev", 1, "game", 2));
    c = DiffGameLinks(links, desired());
    REQUIRE(c.changed.size() == 1);
    CHECK(c.changed[0].instance == 1);
    CHECK(c.changed[0].addr == "10.0.0.1:11210");
    REQUIRE(c.removed.size() == 1);
    CHECK(c.removed[0].instance == 2);
}

namespace
{
/// 构造一个“已消费 Meta、读游标位于 body 起点”的 ReadBuffer，并回读 Meta 做前置断言。
gb::ReadBufferPtr MakeRelayBuffer(const std::string& body, gb::Meta& meta_out)
{
    gb::Meta in{};
    in.mode           = gb::MsgMode::Msg;
    in.user_unique_id = 42;
    in.type           = 40002;
    in.sequence       = 7;
    gb::WriteBuffer wb;
    wb.Append(reinterpret_cast<const char*>(&in), sizeof(in));
    if (!body.empty())
        wb.Append(body.data(), static_cast<int>(body.size()));
    gb::ReadBufferPtr rb(new gb::ReadBuffer());
    wb.SwapOut(rb.get());
    REQUIRE(gb::ReadMeta(rb.get(), meta_out, sizeof(gb::Meta)));
    REQUIRE(meta_out.user_unique_id == 42);
    REQUIRE(meta_out.sequence == 7);
    return rb;
}
} // namespace

TEST_CASE("gateway CopyRelayPayload 按 Meta 后游标读取原始 body", "[unit][gateway]")
{
    // 含内嵌 NUL、非 UTF-8 字节，验证按字节搬运而不是字符串截断。
    const std::string body("raw\0\xff\x01" "payload", 13);
    gb::Meta meta{};
    auto rb = MakeRelayBuffer(body, meta);
    std::string out = "stale";
    REQUIRE(CopyRelayPayload(rb, static_cast<int64_t>(body.size()), out));
    REQUIRE(out.size() == body.size());
    REQUIRE(out == body);

    // 游标已到尾部：再读必须失败且不交付旧内容/半截内容。
    REQUIRE_FALSE(CopyRelayPayload(rb, static_cast<int64_t>(body.size()), out));
    REQUIRE(out.empty());

    // 空 body 是合法帧。
    auto empty = MakeRelayBuffer("", meta);
    REQUIRE(CopyRelayPayload(empty, 0, out));
    REQUIRE(out.empty());
}

TEST_CASE("gateway CopyRelayPayload 拒绝长度不符、超限与空缓冲区", "[unit][gateway]")
{
    const std::string body("0123456789");
    gb::Meta meta{};

    // 声明长度大于实际剩余 → 拒绝并清空输出。
    auto shorter = MakeRelayBuffer(body, meta);
    std::string out = "stale";
    REQUIRE_FALSE(CopyRelayPayload(shorter, static_cast<int64_t>(body.size()) + 1, out));
    REQUIRE(out.empty());

    // 声明长度小于实际剩余 → 同样拒绝，不允许只转发前缀。
    auto longer = MakeRelayBuffer(body, meta);
    out = "stale";
    REQUIRE_FALSE(CopyRelayPayload(longer, static_cast<int64_t>(body.size()) - 1, out));
    REQUIRE(out.empty());

    // 负数长度、超过单帧上限、空缓冲区指针。
    auto valid = MakeRelayBuffer(body, meta);
    out = "stale";
    REQUIRE_FALSE(CopyRelayPayload(valid, -1, out));
    REQUIRE(out.empty());
    REQUIRE_FALSE(CopyRelayPayload(valid, 16 * 1024 * 1024 + 1, out));
    REQUIRE(out.empty());
    REQUIRE_FALSE(CopyRelayPayload(nullptr, 0, out));
    REQUIRE(out.empty());
}

// ---------------------------------------------------------------------------
// 首包路由绑定：过时回调 / 关闭竞态 / 新 epoch 顶号
// ---------------------------------------------------------------------------
TEST_CASE("gateway SessionTable BindRoute 过期 epoch 不覆盖、关闭会话不绑定", "[unit][gateway]")
{
    SessionTable t;
    std::string err;
    auto s_old = FakeSession();
    auto s_new = FakeSession();

    ClientSession first = MakeSession(1001, 1, 1, 1000);
    first.epoch = 5;
    first.session = s_old;
    RouteBindOutcome out = t.BindRoute(first, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    CHECK_FALSE(out.replaced.has_value());
    REQUIRE(t.Find(1001) != nullptr);
    CHECK(t.Find(1001)->session == s_old);

    // 同一连接重绑：不返回 replaced（调用方不应把它当旧连接踢掉）
    ClientSession same = MakeSession(1001, 1, 1, 1500);
    same.epoch = 5;
    same.session = s_old;
    out = t.BindRoute(same, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(t.Find(1001)->session == s_old);

    // 旧 epoch 的迟到回调：忽略，不覆盖当前绑定、不踢当前连接
    ClientSession stale = MakeSession(1001, 1, 2, 2000);
    stale.epoch = 4;
    stale.session = s_new;
    out = t.BindRoute(stale, err);
    CHECK(out.status == RouteBindStatus::StaleEpoch);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(t.Find(1001)->session == s_old);
    CHECK(t.Find(1001)->epoch == 5);
    CHECK(t.Size() == 1);

    // 新 epoch（重登顶号）：新连接胜出，返回旧绑定供调用方清等待项并踢线
    ClientSession newer = MakeSession(1001, 1, 2, 2500);
    newer.epoch = 9;
    newer.session = s_new;
    out = t.BindRoute(newer, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    REQUIRE(out.replaced.has_value());
    CHECK(out.replaced->session == s_old);
    CHECK(out.replaced->epoch == 5);
    CHECK(t.Find(1001)->session == s_new);
    CHECK(t.Find(1001)->epoch == 9);
    CHECK(t.Size() == 1);

    // 校验/绑定期间连接已关闭：不产生新绑定、不覆盖当前绑定、不返回踢线对象
    auto s_closed = FakeSession();
    s_closed->ShutDown();
    ClientSession closed = MakeSession(1001, 1, 3, 3000);
    closed.epoch = 12;
    closed.session = s_closed;
    out = t.BindRoute(closed, err);
    CHECK(out.status == RouteBindStatus::SessionClosed);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(t.Find(1001)->session == s_new);
    CHECK(t.Find(1001)->epoch == 9);
    CHECK(t.Size() == 1);

    // 非法入参仍按 Invalid 拒绝
    ClientSession bad = MakeSession(0);
    CHECK(t.BindRoute(bad, err).status == RouteBindStatus::Invalid);
}

TEST_CASE("gateway SessionTable RollbackRouteBind 只撤当前会话并恢复存活旧绑定", "[unit][gateway]")
{
    SessionTable t;
    std::string err;
    auto s_old = FakeSession();
    auto s_new = FakeSession();

    ClientSession old_cs = MakeSession(1002, 1, 1, 1000);
    old_cs.epoch = 3;
    old_cs.session = s_old;
    REQUIRE(t.BindRoute(old_cs, err).status == RouteBindStatus::Bound);

    // 新连接顶号成功，随后在提交完成前关闭（模拟 Bind 后才发现关闭）
    ClientSession new_cs = MakeSession(1002, 1, 2, 2000);
    new_cs.epoch = 4;
    new_cs.session = s_new;
    RouteBindOutcome out = t.BindRoute(new_cs, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    REQUIRE(out.replaced.has_value());
    s_new->ShutDown();

    ClientSession restored;
    REQUIRE(t.RollbackRouteBind(1002, s_new.get(), &*out.replaced, restored));
    CHECK(restored.session == s_old);
    CHECK(restored.epoch == 3);
    CHECK(t.Find(1002)->session == s_old);
    CHECK(t.Find(1002)->epoch == 3);

    // 当前绑定已不是 expected_session 时不得误回滚（例如更新的连接已接管）
    CHECK_FALSE(t.RollbackRouteBind(1002, s_new.get(), &*out.replaced, restored));
    CHECK(t.Find(1002)->session == s_old);

    // 旧绑定也已关闭时不恢复死绑定，直接移除
    auto s_old2 = FakeSession();
    auto s_new2 = FakeSession();
    ClientSession old2 = MakeSession(1003, 1, 1, 1000);
    old2.epoch = 1;
    old2.session = s_old2;
    REQUIRE(t.BindRoute(old2, err).status == RouteBindStatus::Bound);
    ClientSession new2 = MakeSession(1003, 1, 2, 2000);
    new2.epoch = 2;
    new2.session = s_new2;
    out = t.BindRoute(new2, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    REQUIRE(out.replaced.has_value());
    s_old2->ShutDown();
    s_new2->ShutDown();
    CHECK_FALSE(t.RollbackRouteBind(1003, s_new2.get(), &*out.replaced, restored));
    CHECK(t.Find(1003) == nullptr);
}

TEST_CASE("gateway CommitRouteBind 同步会话表与目录并拒绝过期/关闭提交", "[unit][gateway]")
{
    SessionTable sessions;
    SessionDirectory directory;
    std::string err;
    auto s1 = FakeSession();
    auto s2 = FakeSession();

    ClientSession first = MakeSession(2001, 1, 1, 1000);
    first.epoch = 5;
    first.session = s1;
    RouteBindOutcome out = CommitRouteBind(first, sessions, &directory, 2, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(directory.Size() == 1);
    REQUIRE(sessions.Find(2001) != nullptr);
    CHECK(sessions.Find(2001)->session == s1);

    // 过时回调：不改会话表，也不改目录映射
    ClientSession stale = MakeSession(2001, 1, 1, 2000);
    stale.epoch = 4;
    stale.session = s2;
    out = CommitRouteBind(stale, sessions, &directory, 2, err);
    CHECK(out.status == RouteBindStatus::StaleEpoch);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(sessions.Find(2001)->session == s1);
    CHECK(directory.Size() == 1);

    // 新 epoch 顶号：会话表与目录都切到新连接，并返回旧连接供清理/踢线
    ClientSession newer = MakeSession(2001, 1, 2, 3000);
    newer.epoch = 9;
    newer.session = s2;
    out = CommitRouteBind(newer, sessions, &directory, 2, err);
    REQUIRE(out.status == RouteBindStatus::Bound);
    REQUIRE(out.replaced.has_value());
    CHECK(out.replaced->session == s1);
    CHECK(sessions.Find(2001)->session == s2);
    CHECK(sessions.Find(2001)->epoch == 9);

    // 已关闭连接：不提交、不覆盖当前绑定与目录
    auto s3 = FakeSession();
    s3->ShutDown();
    ClientSession closed = MakeSession(2001, 1, 1, 4000);
    closed.epoch = 10;
    closed.session = s3;
    out = CommitRouteBind(closed, sessions, &directory, 2, err);
    CHECK(out.status == RouteBindStatus::SessionClosed);
    CHECK_FALSE(out.replaced.has_value());
    CHECK(sessions.Find(2001)->session == s2);
    CHECK(directory.Size() == 1);

    // 目录映射当前仍是存活的 s2
    uint64_t pid = 0;
    size_t wi = 0;
    CHECK_FALSE(directory.TakeBySession(s1.get(), pid, wi));
    CHECK_FALSE(directory.TakeBySession(s3.get(), pid, wi));
    REQUIRE(directory.TakeBySession(s2.get(), pid, wi));
    CHECK(pid == 2001);
    CHECK(wi == 2);
}

// ---------------------------------------------------------------------------
// 回包来源校验：来源 game 不匹配时不消费等待项
// ---------------------------------------------------------------------------
TEST_CASE("gateway PendingReplyTable TakeFromGame 来源不匹配保留等待项", "[unit][gateway]")
{
    PendingReplyTable t;
    auto client = FakeSession();
    auto other = FakeSession();
    PendingReply out;

    REQUIRE(t.Add(1001, 7, client, 7, 2, 1000));
    // 来自错误 game 实例：不消费，返回期望实例，等待项仍保留
    for (int wrong : {1, 3})
    {
        const PendingTakeResult res = t.TakeFromGame(1001, 7, wrong, out);
        CHECK(res.status == PendingTakeStatus::GameMismatch);
        CHECK(res.expected_game_instance == 2);
        CHECK(t.Size() == 1);
    }
    // 正确来源仍能取到原等待项
    const PendingTakeResult ok = t.TakeFromGame(1001, 7, 2, out);
    CHECK(ok.status == PendingTakeStatus::Taken);
    CHECK(ok.expected_game_instance == 0);
    CHECK(out.player_id == 1001);
    CHECK(out.client == client);
    CHECK(out.game_instance == 2);
    CHECK(t.Size() == 0);

    // 已消费后再来：NotFound
    const PendingTakeResult missing = t.TakeFromGame(1001, 7, 2, out);
    CHECK(missing.status == PendingTakeStatus::NotFound);
    CHECK(missing.expected_game_instance == 0);

    // 不同玩家同 sequence 互不干扰
    REQUIRE(t.Add(1002, 7, other, 7, 3, 1000));
    CHECK(t.TakeFromGame(1001, 7, 2, out).status == PendingTakeStatus::NotFound);
    CHECK(t.Size() == 1);
    CHECK(t.TakeFromGame(1002, 7, 3, out).status == PendingTakeStatus::Taken);
}

// ---------------------------------------------------------------------------
// route.del 定向 db owner 与空目录回退
// ---------------------------------------------------------------------------
TEST_CASE("gateway SelectDbRouteDelTarget 按 owner 定向并空目录回退 db.req", "[unit][gateway]")
{
    const std::vector<int> dbs{1, 2, 3};
    for (uint64_t pid : {uint64_t{1}, uint64_t{42}, uint64_t{0x123456789ULL}})
    {
        const int owner = gb::contracts::SelectDbOwner(pid, dbs);
        REQUIRE(owner > 0);
        const DbRouteDelTarget target = SelectDbRouteDelTarget(pid, dbs);
        CHECK(target.owner_instance == owner);
        CHECK(target.subject == gb::nats::Instance("db", "req", owner));
        CHECK(target.subject == ("db.req." + std::to_string(owner)));
    }
    // 目标随 player_id 分散到多个 db 实例（不是固定 instance 1）
    std::set<int> owners;
    for (uint64_t pid = 1; pid <= 200; ++pid)
        owners.insert(SelectDbRouteDelTarget(pid, dbs).owner_instance);
    CHECK(owners.size() > 1);

    // 非法实例号被过滤，仍能选出合法 owner
    const DbRouteDelTarget cleaned = SelectDbRouteDelTarget(42, {0, -1, 2});
    CHECK(cleaned.owner_instance == 2);
    CHECK(cleaned.subject == "db.req.2");

    // 空目录 / 全非法 / 目录未就绪：回退任意层 db.req
    for (const std::vector<int>& empty : {std::vector<int>{}, std::vector<int>{0, -5}})
    {
        const DbRouteDelTarget target = SelectDbRouteDelTarget(42, empty);
        CHECK(target.owner_instance == 0);
        CHECK(target.subject == gb::nats::Any("db", "req"));
        CHECK(target.subject == "db.req");
    }
    // owner 超出定向 subject 合法实例号：同样回退，不生成非法 subject
    const DbRouteDelTarget overflow = SelectDbRouteDelTarget(42, {101});
    CHECK(overflow.owner_instance == 0);
    CHECK(overflow.subject == "db.req");
}
