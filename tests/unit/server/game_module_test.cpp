#include <map>
#include <set>
#include <asio.hpp>
#include <asio/error.hpp>
#include <atomic>
#include <functional>
#include <string_view>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <etcd/KeepAlive.hpp>
#include <etcd/Response.hpp>
#include <etcd/SyncClient.hpp>
#include <etcd/Value.hpp>
#include <etcd/Watcher.hpp>
#include <etcd/v3/Transaction.hpp>
#include <async_simple/coro/Lazy.h>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/Promise.h>
#include <coroutine>
#include <exception>
#include <optional>
#include <climits>
#include <iostream>
#include <string.h>
#include <initializer_list>
#include <spdlog/spdlog.h>
#include <source_location>
#include <catch2/catch_test_macros.hpp>
#include "auth/auth.pb.h"
#include "route/route.pb.h"
#include "player/player_login.pb.h"
#include "game/game_client.pb.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <utility>

import gb.contracts;
import gb.server.game.core;

// ============================================================================
// tests/unit/server/game_module_test.cpp — game_server 纯逻辑模块单测
//
// 覆盖：PlayerTable / GateSelector（状态）、game_protocol（协议视图）、
//       GameLoginService（登录编排，用 fake loader / reporter 隔离 IO）。
// 不启动 NATS / etcd / TCP，全部同步 fake 回调。
// ============================================================================




using namespace gb::game;

namespace
{

GamePlayer MakePlayer(uint64_t id, uint64_t epoch = 1, int group = 1, int inst = 1)
{
    GamePlayer p;
    p.player_id     = id;
    p.username      = "u" + std::to_string(id);
    p.level         = 3;
    p.exp           = 42;
    p.epoch         = epoch;
    p.group         = group;
    p.game_instance = inst;
    p.gate_addr     = "127.0.0.1:11401";
    return p;
}

/// 同步 fake：直接以预设 code / data 调用回调，行为完全可控。
class FakeLoader : public IPlayerLoader
{
public:
    int             code{0};
    PlayerLoadData  data;
    int             calls{0};
    uint64_t        last_id{0};
    std::string     last_username;

    void Load(uint64_t player_id, const std::string& username, Done done) override
    {
        ++calls;
        last_id       = player_id;
        last_username = username;
        done(code, data);
    }
};

class FakeReporter : public IRouteReporter
{
public:
    int        code{0};
    int        calls{0};
    GamePlayer last;

    void Report(const GamePlayer& p, Done done) override
    {
        ++calls;
        last = p;
        done(code);
    }
};

/// 可变的 gate 目录：模拟 etcd 发现结果在运行期增删 gate。
class FakeGatewayDirectory : public IGatewayDirectory
{
public:
    std::vector<std::string> addrs;

    std::vector<std::string> GatewayAddrs() const override { return addrs; }
};

struct Fixture
{
    std::shared_ptr<PlayerTable>          players  = std::make_shared<PlayerTable>();
    std::shared_ptr<GateSelector>         selector = std::make_shared<GateSelector>();
    std::shared_ptr<FakeLoader>           loader   = std::make_shared<FakeLoader>();
    std::shared_ptr<FakeReporter>         reporter = std::make_shared<FakeReporter>();
    std::shared_ptr<FakeGatewayDirectory> gate_dir = std::make_shared<FakeGatewayDirectory>();

    LoginServiceDeps Deps(int group = 1, int inst = 1,
                          std::vector<std::string> gates = {"127.0.0.1:11401", "127.0.0.1:11402"})
    {
        LoginServiceDeps d;
        d.players       = players;
        d.selector      = selector;
        d.loader        = loader;
        d.reporter      = reporter;
        gate_dir->addrs = std::move(gates);
        d.gates         = gate_dir;
        d.group         = group;
        d.game_instance = inst;
        return d;
    }

    LoginRequest Req(uint64_t id = 1001, uint64_t epoch = 7)
    {
        LoginRequest r;
        r.player_id = id;
        r.username  = "alice";
        r.token     = "tk";
        r.epoch     = epoch;
        return r;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// PlayerTable
// ---------------------------------------------------------------------------
TEST_CASE("game PlayerTable add/find/remove/clear", "[unit][game]")
{
    PlayerTable t;
    std::string err;
    CHECK(t.Size() == 0);
    CHECK_FALSE(t.IsBound(1001));
    CHECK_FALSE(t.Remove(1001));

    CHECK(t.Add(MakePlayer(1001), err));
    REQUIRE(t.Find(1001) != nullptr);
    CHECK(t.Find(1001)->username == "u1001");
    CHECK(t.Find(1001)->level == 3);
    CHECK(t.IsBound(1001));
    CHECK(t.Size() == 1);

    CHECK(t.Remove(1001));
    CHECK_FALSE(t.IsBound(1001));

    CHECK(t.Add(MakePlayer(1002), err));
    CHECK(t.Add(MakePlayer(1003), err));
    CHECK(t.Size() == 2);
    t.Clear();
    CHECK(t.Size() == 0);
}

TEST_CASE("game PlayerTable rejects invalid fields", "[unit][game]")
{
    PlayerTable t;
    std::string err;
    GamePlayer p = MakePlayer(0);
    CHECK_FALSE(t.Add(p, err));
    CHECK(err.find("非法") != std::string::npos);

    p = MakePlayer(1001);
    p.group = -1;
    CHECK_FALSE(t.Add(p, err));

    p = MakePlayer(1001);
    p.game_instance = 0;
    CHECK_FALSE(t.Add(p, err));
    CHECK(t.Size() == 0);
}

TEST_CASE("game PlayerTable epoch guard", "[unit][game]")
{
    PlayerTable t;
    std::string err;
    CHECK(t.Add(MakePlayer(1001, 10), err));

    // 旧 epoch 拒绝，原记录不变
    CHECK_FALSE(t.Add(MakePlayer(1001, 9), err));
    CHECK(err.find("旧 epoch") != std::string::npos);
    CHECK(t.Find(1001)->epoch == 10);

    // 相同 epoch 允许覆盖（重登/刷新数据），新 epoch 允许顶号
    auto same = MakePlayer(1001, 10);
    same.level = 99;
    CHECK(t.Add(same, err));
    CHECK(t.Find(1001)->level == 99);
    CHECK(t.Add(MakePlayer(1001, 11), err));
    CHECK(t.Find(1001)->epoch == 11);
}

// ---------------------------------------------------------------------------
// GateSelector
// ---------------------------------------------------------------------------
TEST_CASE("game GateSelector round-robin", "[unit][game]")
{
    GateSelector s;
    CHECK(s.Select({}).empty());
    CHECK(s.Cursor() == 0);

    const std::vector<std::string> gates{"a:1", "b:2", "c:3"};
    CHECK(s.Select(gates) == "a:1");
    CHECK(s.Select(gates) == "b:2");
    CHECK(s.Select(gates) == "c:3");
    CHECK(s.Select(gates) == "a:1");
    CHECK(s.Cursor() == 1);
}

TEST_CASE("game GateSelector handles changing gate list", "[unit][game]")
{
    GateSelector s;
    CHECK(s.Select({"a"}) == "a");
    // 单元素列表轮询后 cursor 归 0；换成两元素列表仍从下标 0 开始
    CHECK(s.Select({"b", "c"}) == "b");
    CHECK(s.Select({"b", "c"}) == "c");
    CHECK(s.Cursor() == 0);
}

// ---------------------------------------------------------------------------
// game_protocol：protobuf ↔ 纯结构
// ---------------------------------------------------------------------------
TEST_CASE("game protocol login request/reply round trip", "[unit][game]")
{
    PlayerLoginReq pb;
    pb.set_player_id(1001);
    pb.set_username("alice");
    pb.set_token("tk");
    pb.set_epoch(7);
    const LoginRequest r = ToLoginRequest(pb);
    CHECK(r.player_id == 1001);
    CHECK(r.username == "alice");
    CHECK(r.token == "tk");
    CHECK(r.epoch == 7);

    PlayerLoginResp ok;
    LoginReply reply;
    reply.code = kLoginOk;
    reply.message = "ok";
    reply.player_id = 1001;
    reply.gate_addr = "127.0.0.1:11401";
    reply.group = 1;
    reply.game_instance = 2;
    reply.epoch = 7;
    FromLoginReply(ok, reply);
    CHECK(ok.code() == kLoginOk);
    CHECK(ok.gate_addr() == "127.0.0.1:11401");
    CHECK(ok.group() == 1);
    CHECK(ok.game_instance() == 2);
    CHECK(ok.epoch() == 7);

    PlayerLoginResp bad;
    LoginReply fail;
    fail.code = kLoginNoGateway;
    fail.message = "no gateway in this group";
    FromLoginReply(bad, fail);
    CHECK(bad.code() == kLoginNoGateway);
    CHECK(bad.gate_addr().empty());
}

TEST_CASE("game protocol player load / game player", "[unit][game]")
{
    PlayerLoadResp pb;
    pb.set_code(0);
    pb.set_player_id(1001);
    pb.set_username("alice");
    pb.set_level(5);
    pb.set_exp(88);
    const PlayerLoadData d = ToPlayerLoadData(pb);
    CHECK(d.player_id == 1001);
    CHECK(d.level == 5);
    CHECK(d.exp == 88);

    LoginRequest req;
    req.player_id = 1001;
    req.username = "alice";
    req.token = "tk";
    req.epoch = 9;
    const GamePlayer p = BuildGamePlayer(req, 3, 2, "g:1", d);
    CHECK(p.player_id == 1001);
    CHECK(p.username == "alice");
    CHECK(p.level == 5);
    CHECK(p.exp == 88);
    CHECK(p.epoch == 9);
    CHECK(p.group == 3);
    CHECK(p.game_instance == 2);
    CHECK(p.gate_addr == "g:1");
    CHECK(p.token == "tk");

    // db 没带 username 时回落登录请求；level 非法时回落 1
    PlayerLoadData empty;
    const GamePlayer p2 = BuildGamePlayer(req, 1, 1, "g:2", empty);
    CHECK(p2.username == "alice");
    CHECK(p2.level == 1);
}

TEST_CASE("game protocol route request / echo / subject", "[unit][game]")
{
    const GamePlayer p = MakePlayer(1001, 7, 2, 3);
    RouteRequest rr = BuildRouteRequest(p, "game.2.3");
    CHECK(rr.player_id() == 1001);
    CHECK(rr.group() == 2);
    CHECK(rr.game_instance() == 3);
    CHECK(rr.gate_addr() == p.gate_addr);
    CHECK(rr.epoch() == 7);
    CHECK(rr.subject() == "game.2.3");

    ClientMessage cm;
    cm.set_player_id(1001);
    cm.set_payload("hello");
    cm.set_sequence(66);
    const EchoMessage echo = BuildEcho(cm);
    CHECK(echo.player_id() == 1001);
    CHECK(echo.payload() == "hello");
    CHECK(echo.sequence() == 66);

    CHECK(gb::config::RuntimeConfig::GameSubject(2, 3) == "game.2.3");
    CHECK(PlayerLoginSubject(2, 3) == "game.2.3.player.login");
}

TEST_CASE("game protocol gateway addrs from registry", "[unit][game]")
{
    std::vector<gb::ServiceInstance> gateways;
    gb::ServiceInstance a;
    a.service = "gateway";
    a.tcp_addr = "10.0.0.1:11401";
    gateways.push_back(a);
    gb::ServiceInstance b;              // 无地址的实例要被丢弃
    b.service = "gateway";
    gateways.push_back(b);
    gb::ServiceInstance c;
    c.tcp_addr = "10.0.0.2:11402";
    gateways.push_back(c);

    const auto addrs = GatewayAddrs(gateways);
    REQUIRE(addrs.size() == 2);
    CHECK(addrs[0] == "10.0.0.1:11401");
    CHECK(addrs[1] == "10.0.0.2:11402");
    CHECK(GatewayAddrs({}).empty());
}

// ---------------------------------------------------------------------------
// GameLoginService 编排
// ---------------------------------------------------------------------------
TEST_CASE("game login service happy path", "[unit][game]")
{
    Fixture f;
    f.loader->data.player_id = 1001;
    f.loader->data.username = "alice";
    f.loader->data.level = 4;
    f.loader->data.exp = 50;
    GameLoginService svc(f.Deps(2, 3, {"gate-a", "gate-b"}));

    LoginReply out;
    int calls = 0;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; ++calls; });

    CHECK(calls == 1);
    CHECK(out.code == kLoginOk);
    CHECK(out.player_id == 1001);
    CHECK(out.gate_addr == "gate-a");   // 第一次轮询
    CHECK(out.group == 2);
    CHECK(out.game_instance == 3);
    CHECK(out.epoch == 7);
    CHECK(f.loader->calls == 1);
    CHECK(f.loader->last_id == 1001);
    CHECK(f.loader->last_username == "alice");
    CHECK(f.reporter->calls == 1);
    CHECK(f.reporter->last.gate_addr == "gate-a");

    REQUIRE(f.players->Find(1001) != nullptr);
    CHECK(f.players->Find(1001)->level == 4);
    CHECK(f.players->Find(1001)->exp == 50);
    CHECK(f.players->Find(1001)->group == 2);
    CHECK(f.players->Find(1001)->game_instance == 3);

    // 第二次登录换下一个 gate，且不重复构造服务
    LoginReply out2;
    svc.Login(f.Req(1002, 8), [&](const LoginReply& r) { out2 = r; });
    CHECK(out2.code == kLoginOk);
    CHECK(out2.gate_addr == "gate-b");
    CHECK(f.players->Size() == 2);
}

TEST_CASE("game login service bad request", "[unit][game]")
{
    Fixture f;
    GameLoginService svc(f.Deps());
    int calls = 0;
    auto check = [&](const LoginRequest& req) {
        LoginReply out;
        svc.Login(req, [&](const LoginReply& r) { out = r; ++calls; });
        CHECK(out.code == kLoginBadRequest);
        CHECK(out.player_id == 0);
    };
    check(f.Req(0));                       // player_id 缺失
    check(f.Req(1001, 0));                 // epoch 缺失
    LoginRequest no_name = f.Req();
    no_name.username.clear();
    check(no_name);
    LoginRequest no_token = f.Req();
    no_token.token.clear(); // 登录必须带 db 签发的会话 token（后续消息鉴权凭据）
    check(no_token);
    CHECK(calls == 4);
    CHECK(f.loader->calls == 0);
    CHECK(f.reporter->calls == 0);
    CHECK(f.players->Size() == 0);
}

TEST_CASE("game login service missing dependency is bad request", "[unit][game]")
{
    Fixture f;
    auto d = f.Deps();
    d.loader.reset();
    GameLoginService svc(d);
    LoginReply out;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginBadRequest);
}

TEST_CASE("game login service no gateway in group", "[unit][game]")
{
    Fixture f;
    GameLoginService svc(f.Deps(1, 1, {}));
    LoginReply out;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginNoGateway);
    CHECK(f.loader->calls == 0);
    CHECK(f.players->Size() == 0);
}

TEST_CASE("game login service reads live gateway directory", "[unit][game]")
{
    Fixture f;
    f.loader->data.player_id = 1001;
    f.loader->data.username  = "alice";
    GameLoginService svc(f.Deps(1, 1, {"gate-old"}));

    LoginReply out;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; });
    REQUIRE(out.code == kLoginOk);
    CHECK(out.gate_addr == "gate-old");

    // gate 扩缩容后同一服务实例下一次登录立即读到新列表，无需重启 game
    f.gate_dir->addrs = {"gate-new-1", "gate-new-2"};
    svc.Login(f.Req(1002), [&](const LoginReply& r) { out = r; });
    REQUIRE(out.code == kLoginOk);
    CHECK(out.gate_addr == "gate-new-1");

    // 同组 gate 全部下线：返回 no gateway，不加载玩家数据
    f.gate_dir->addrs.clear();
    const int load_calls = f.loader->calls;
    svc.Login(f.Req(1003), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginNoGateway);
    CHECK(f.loader->calls == load_calls);
}

TEST_CASE("game login service player load failed", "[unit][game]")
{
    Fixture f;
    f.loader->code = 3;
    GameLoginService svc(f.Deps());
    LoginReply out;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginLoadFailed);
    CHECK(f.reporter->calls == 0);
    CHECK(f.players->Size() == 0);
}

TEST_CASE("game login service stale epoch rejected", "[unit][game]")
{
    Fixture f;
    std::string err;
    CHECK(f.players->Add(MakePlayer(1001, 20), err));
    GameLoginService svc(f.Deps());
    LoginReply out;
    svc.Login(f.Req(1001, 7), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginStaleEpoch);
    CHECK(f.reporter->calls == 0);
    CHECK(f.players->Find(1001)->epoch == 20);   // 原记录未被破坏
}

TEST_CASE("game login service route failure rolls back player table", "[unit][game]")
{
    Fixture f;
    f.reporter->code = 1;
    GameLoginService svc(f.Deps());
    LoginReply out;
    svc.Login(f.Req(), [&](const LoginReply& r) { out = r; });
    CHECK(out.code == kLoginRouteFailed);
    CHECK(f.reporter->calls == 1);
    CHECK(f.players->Size() == 0);              // 回滚，不留「路由不到」的玩家
    CHECK_FALSE(f.players->IsBound(1001));
}

TEST_CASE("game login code names", "[unit][game]")
{
    CHECK(std::string(LoginCodeName(kLoginOk)) == "ok");
    CHECK(std::string(LoginCodeName(kLoginBadRequest)) == "bad login request");
    CHECK(std::string(LoginCodeName(kLoginNoGateway)) == "no gateway in this group");
    CHECK(std::string(LoginCodeName(kLoginLoadFailed)) == "player data load failed");
    CHECK(std::string(LoginCodeName(kLoginStaleEpoch)) == "stale epoch rejected");
    CHECK(std::string(LoginCodeName(kLoginRouteFailed)) == "player route report failed");
    CHECK(std::string(LoginCodeName(999)) == "unknown login error");
}

// ---------------------------------------------------------------------------
// 断线通知：按 epoch 移出玩家（顶号后旧连接的离线通知不得误删新会话）
// ---------------------------------------------------------------------------
TEST_CASE("game RemovePlayerOnOffline epoch guard", "[unit][game]")
{
    PlayerTable t;
    std::string err;
    REQUIRE(t.Add(MakePlayer(1001, 20), err));
    REQUIRE(t.Add(MakePlayer(1002, 5), err));

    CHECK(RemovePlayerOnOffline(t, 0, 20) == OfflineOutcome::NotFound);
    CHECK(RemovePlayerOnOffline(t, 9999, 20) == OfflineOutcome::NotFound);

    // 旧 epoch 的离线通知（顶号前的连接）被忽略
    CHECK(RemovePlayerOnOffline(t, 1001, 10) == OfflineOutcome::StaleEpoch);
    CHECK(t.IsBound(1001));

    // epoch 一致移除；epoch == 0 不做比较
    CHECK(RemovePlayerOnOffline(t, 1001, 20) == OfflineOutcome::Removed);
    CHECK_FALSE(t.IsBound(1001));
    CHECK(t.Size() == 1);
    CHECK(RemovePlayerOnOffline(t, 1002, 0) == OfflineOutcome::Removed);
    CHECK(t.Size() == 0);
    CHECK(t.Find(1001) == nullptr);
}

// ---------------------------------------------------------------------------
// 玩家业务数据字段校验（MongoDB player_data）
// ---------------------------------------------------------------------------
TEST_CASE("game player data: level/exp 校验", "[unit][game]")
{
    std::string err;
    CHECK(ValidatePlayerData(1, 0, err));
    CHECK(err.empty());
    CHECK(ValidatePlayerData(12, 3456, err));
    CHECK(ValidatePlayerData(10000, 9999999999LL, err));

    CHECK_FALSE(ValidatePlayerData(0, 0, err));
    CHECK(err.find("level") != std::string::npos);
    CHECK_FALSE(ValidatePlayerData(-1, 0, err));
    CHECK_FALSE(ValidatePlayerData(10001, 0, err));
    CHECK_FALSE(ValidatePlayerData(1, -1, err));
    CHECK(err.find("exp") != std::string::npos);
}
