#include <algorithm>
#include <array>
#include <chrono>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string_view>
#include <set>
#include <asio.hpp>
#include <nats/nats.h>
#include <unordered_map>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <atomic>
#include <functional>
#include <tuple>
#include <type_traits>
#include <async_simple/coro/FutureAwaiter.h>
#include <cstring>
#include <cassert>
#include <thread>
#include <shared_mutex>
#include <unordered_set>
#include <concurrentqueue.h>
#include <condition_variable>
#include <future>
#include <limits>
#include <async_simple/Executor.h>
#include <coroutine>
#include <optional>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <lua.hpp>
#include <climits>
#include <iostream>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>
#include <cstddef>

import gb.base.metrics;
import gb.contracts;
import gb.middleware.nats;
import gb.runtime.router;
import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/nats_shard_dispatch_test.cpp — NATS 分片订阅分发骨架单测
//
// 覆盖「NATS 入站统一接入 Router 选线程 + 目标线程按 type 查 handler」的全部
// 纯逻辑分支（不依赖真实 NATS / 外部服务）：
//   1. NatsShardHandlerTable：一个主题多个编号、精确编号优先、默认处理器、
//      槽位 0 全局兜底、重复登记覆盖、越界/空回调、Clear、指标；
//   2. ResolveShardWorkerIndex：无 Normal Worker、Stateless 混合哈希分片、uid==0 主线程、
//      未 Frozen、Stateful 实体表、Stateful 未绑定丢弃 / AllowUnboundTypes 兜底；
//   3. CompleteShardPlayerId：老消息身份补全与异常；
//   4. 组合链路：同玩家同线程 + 多编号各进各的回调 + Stateful 一次投准；
//   5. Request / Reply 边界：Request 正常分发且 reply_to 透传，Response 不进表。
// ============================================================================



namespace
{

constexpr uint32_t kTypeChat  = 70001;
constexpr uint32_t kTypeMail  = 60001;
constexpr uint32_t kTypeOther = 79999;

std::shared_ptr<gb::Worker> MakeWorker(size_t index)
{
    auto w = std::make_shared<gb::Worker>(gb::Worker::WorkerType::NORMAL);
    w->Init(static_cast<uint32_t>(index), index);
    return w;
}

gb::Meta MakeMeta(uint32_t type, uint64_t uid, gb::MsgMode mode = gb::Msg)
{
    gb::Meta meta{};
    meta.mode           = mode;
    meta.user_unique_id = uid;
    meta.type           = type;
    return meta;
}

std::vector<uint8_t> Body(std::initializer_list<uint8_t> bytes)
{
    return std::vector<uint8_t>(bytes);
}

/// 模拟注入的运行时解析器：直接委托给真实 Router（S6 起由 assembly 注入）。
size_t ResolveShard(const gb::Router& router, uint32_t type, uint64_t uid, size_t count)
{
    return gb::ResolveShardWorkerIndex(
        [&router](uint32_t t, uint64_t u) { return router.ResolveWorkerIndex(t, u); },
        type, uid, count);
}

/// 模拟 OnNatsSubMsg 的分片分支决策（真实实现里投递由 PostToWorker 完成）。
bool DispatchInbound(const gb::Router& router, gb::NatsShardHandlerTable& table,
                     size_t normal_worker_count, const gb::Meta& meta,
                     const std::vector<uint8_t>& body, const std::string& reply_to,
                     size_t& out_target)
{
    out_target = ResolveShard(
        router, meta.type, meta.user_unique_id, normal_worker_count);
    if (out_target == gb::Router::kInvalidWorkerIndex)
        return false;
    auto entry = table.Entry(out_target);
    if (!entry)
        entry = table.Entry(0);
    if (!entry)
        return false;
    (*entry)(meta, body, reply_to);
    return true;
}

double DroppedNoHandler()
{
    return gb::metrics::Registry::Instance().CounterValue(
        "gb_nats_messages_dropped_total", {{"reason", "no_handler"}});
}

double SkippedResponse()
{
    return gb::metrics::Registry::Instance().CounterValue(
        "gb_nats_shard_dispatch_skipped_total", {{"reason", "response"}});
}

} // namespace

TEST_CASE("nats shard: 同一主题多个编号各进各的回调，且 meta/body/reply_to 透传",
          "[unit][nats][sharding]")
{
    gb::NatsShardHandlerTable table;
    int  chat_calls = 0, mail_calls = 0;
    gb::Meta seen_chat{}, seen_mail{};
    std::vector<uint8_t> seen_body;
    std::string          seen_reply;

    constexpr size_t kSlot = 2;
    table.RegisterType(kSlot, kTypeChat,
        [&](const gb::Meta& m, const std::vector<uint8_t>& b, const std::string& r) {
            ++chat_calls;
            seen_chat = m;
            seen_body = b;
            seen_reply = r;
        });
    table.RegisterType(kSlot, kTypeMail,
        [&](const gb::Meta& m, const std::vector<uint8_t>&, const std::string&) {
            ++mail_calls;
            seen_mail = m;
        });

    REQUIRE(table.EntryCount() == 1);
    REQUIRE(table.TypeCount(kSlot) == 2);
    REQUIRE(table.Entry(kSlot));

    const auto body = Body({1, 2, 3});
    REQUIRE(table.Dispatch(kSlot, MakeMeta(kTypeChat, 7), body, "_INBOX.W1.N0"));
    REQUIRE(table.Dispatch(kSlot, MakeMeta(kTypeMail, 7), {}, ""));

    REQUIRE(chat_calls == 1);
    REQUIRE(mail_calls == 1);
    REQUIRE(seen_chat.type == kTypeChat);
    REQUIRE(seen_chat.user_unique_id == 7);
    REQUIRE(seen_mail.type == kTypeMail);
    REQUIRE(seen_body == body);
    REQUIRE(seen_reply == "_INBOX.W1.N0");

    // 精确编号优先于默认处理器
    int default_calls = 0;
    table.RegisterDefault(kSlot,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++default_calls;
        });
    REQUIRE(table.Dispatch(kSlot, MakeMeta(kTypeChat, 7), {}, ""));
    REQUIRE(chat_calls == 2);
    REQUIRE(default_calls == 0);

    // 未登记编号走本槽位默认处理器
    REQUIRE(table.Dispatch(kSlot, MakeMeta(kTypeOther, 7), {}, ""));
    REQUIRE(default_calls == 1);
}

TEST_CASE("nats shard: 槽位 0 表作为全局兜底，投递线程不变",
          "[unit][nats][sharding]")
{
    gb::NatsShardHandlerTable table;
    int global_type = 0, global_default = 0, slot_fallback = 0;

    table.RegisterType(0, kTypeMail,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++global_type;
        });
    table.RegisterDefault(0,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++global_default;
        });
    // 槽位 3 完全没登记 → 查表时回退槽位 0
    REQUIRE_FALSE(table.Entry(3));
    REQUIRE(table.Dispatch(3, MakeMeta(kTypeMail, 9), {}, ""));
    REQUIRE(global_type == 1);
    REQUIRE(table.Dispatch(3, MakeMeta(kTypeOther, 9), {}, ""));
    REQUIRE(global_default == 1);

    // 槽位 2 有自己的默认处理器：优先自己的，不回退槽位 0
    table.RegisterDefault(2,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++slot_fallback;
        });
    REQUIRE(table.Dispatch(2, MakeMeta(kTypeOther, 9), {}, ""));
    REQUIRE(slot_fallback == 1);
    REQUIRE(global_default == 1);
    // 槽位 2 没有 kTypeChat，槽位 0 也没有 → 用槽位 2 的默认处理器
    REQUIRE(table.Dispatch(2, MakeMeta(kTypeChat, 9), {}, ""));
    REQUIRE(slot_fallback == 2);

    REQUIRE(table.EntryCount() == 2); // 槽位 0 与槽位 2
}

TEST_CASE("nats shard: Request 走 type 分发且 reply_to 透传，Response 不进表",
          "[unit][nats][sharding]")
{
    gb::NatsShardHandlerTable table;
    int  calls = 0;
    gb::MsgMode seen_mode = gb::Response;
    std::string seen_reply;
    table.RegisterType(2, kTypeChat,
        [&](const gb::Meta& m, const std::vector<uint8_t>&, const std::string& r) {
            ++calls;
            seen_mode = m.mode;
            seen_reply = r;
        });

    const double skipped_before = SkippedResponse();
    REQUIRE_FALSE(table.Dispatch(2, MakeMeta(kTypeChat, 7, gb::Response),
                                 {}, "_INBOX.W1.N0"));
    REQUIRE(calls == 0);
    REQUIRE(SkippedResponse() == skipped_before + 1);

    REQUIRE(table.Dispatch(2, MakeMeta(kTypeChat, 7, gb::Request),
                           {}, "_INBOX.W1.N1"));
    REQUIRE(calls == 1);
    REQUIRE(seen_mode == gb::Request);
    REQUIRE(seen_reply == "_INBOX.W1.N1");

    REQUIRE(table.Dispatch(2, MakeMeta(kTypeChat, 7, gb::Msg), {}, ""));
    REQUIRE(calls == 2);
    REQUIRE(seen_mode == gb::Msg);
    REQUIRE(SkippedResponse() == skipped_before + 1);

    // 通过分发入口调用同样遵守边界
    auto entry = table.Entry(2);
    REQUIRE(entry);
    (*entry)(MakeMeta(kTypeChat, 7, gb::Response), {}, "_INBOX.W1.N2");
    REQUIRE(calls == 2);
    REQUIRE(SkippedResponse() == skipped_before + 2);
}

TEST_CASE("nats shard: 未知编号 / 越界槽位 / 空回调 / 重复登记 / Clear",
          "[unit][nats][sharding]")
{
    gb::NatsShardHandlerTable table;
    int calls_a = 0, calls_b = 0;

    table.RegisterType(1, kTypeChat,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++calls_a;
        });
    table.RegisterType(1, kTypeChat,
        [&](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
            ++calls_b;
        });
    REQUIRE(table.TypeCount(1) == 1);
    REQUIRE(table.Dispatch(1, MakeMeta(kTypeChat, 7), {}, ""));
    REQUIRE(calls_a == 0); // 后者覆盖前者
    REQUIRE(calls_b == 1);

    const double dropped_before = DroppedNoHandler();
    REQUIRE_FALSE(table.Dispatch(1, MakeMeta(kTypeOther, 7), {}, ""));
    REQUIRE_FALSE(table.Dispatch(gb::NatsMaxWorkerSlots, MakeMeta(kTypeChat, 7), {}, ""));
    REQUIRE_FALSE(table.Entry(gb::NatsMaxWorkerSlots));
    REQUIRE(DroppedNoHandler() == dropped_before + 1);

    // 越界槽位 / 空回调登记无效
    table.RegisterType(gb::NatsMaxWorkerSlots, kTypeOther,
        [](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {});
    table.RegisterDefault(gb::NatsMaxWorkerSlots,
        [](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {});
    table.RegisterType(3, kTypeOther, {});
    table.RegisterDefault(3, {});
    REQUIRE(table.TypeCount(gb::NatsMaxWorkerSlots) == 0);
    REQUIRE(table.TypeCount(3) == 0);
    REQUIRE_FALSE(table.Entry(3));
    REQUIRE(table.EntryCount() == 1);

    table.Clear();
    REQUIRE(table.EntryCount() == 0);
    REQUIRE(table.TypeCount(1) == 0);
    REQUIRE_FALSE(table.Entry(1));
    REQUIRE_FALSE(table.Dispatch(1, MakeMeta(kTypeChat, 7), {}, ""));
}

TEST_CASE("nats shard: 无 Normal Worker 时固定主线程槽位 0",
          "[unit][nats][sharding][router]")
{
    gb::Router stateless;
    stateless.SetPolicy(gb::Router::Policy::Stateless);
    REQUIRE(ResolveShard(stateless, kTypeChat, 7, 0) == 0);
    REQUIRE(ResolveShard(stateless, kTypeChat, 0, 0) == 0);

    gb::Router stateful;
    stateful.SetPolicy(gb::Router::Policy::Stateful);
    stateful.BindEntity(100, 200, 3);
    stateful.FreezeEntityRoutes();
    // 即便实体已绑定到 3 号 Worker，没有分片概念时仍固定主线程
    REQUIRE(ResolveShard(stateful, kTypeChat, 100, 0) == 0);
    REQUIRE(ResolveShard(stateful, kTypeChat, 999, 0) == 0);
}

TEST_CASE("nats shard: Stateless 选线程与 ShardWorkerIndex 一致，uid==0 落主线程，未 Freeze 丢弃",
          "[unit][nats][sharding][router]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateless);
    auto w1 = MakeWorker(1);
    auto w2 = MakeWorker(2);
    auto w3 = MakeWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);

    // 冻结前 GetWorkerRef 为空：Router 判定无法路由（启动窗口特性，与 TCP 一致）
    REQUIRE(ResolveShard(router, kTypeChat, 7, 3) ==
          gb::Router::kInvalidWorkerIndex);

    router.Freeze();
    for (uint64_t uid = 1; uid < 64; ++uid)
    {
        REQUIRE(ResolveShard(router, kTypeChat, uid, 3) ==
              gb::ShardWorkerIndex(uid, 3));
        REQUIRE(ResolveShard(router, kTypeMail, uid, 3) ==
              ResolveShard(router, kTypeChat, uid, 3));
    }
    // 系统消息（无身份）固定主线程
    REQUIRE(ResolveShard(router, kTypeChat, 0, 3) == 0);
    REQUIRE(ResolveShard(router, kTypeMail, 0, 3) == 0);
}

TEST_CASE("nats shard: Stateful 按实体表一次投准，未绑定直接丢弃",
          "[unit][nats][sharding][router]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);
    router.AllowUnboundTypes({static_cast<uint32_t>(gb::MT_Scene_ClientMsg)});
    auto w1 = MakeWorker(1);
    auto w2 = MakeWorker(2);
    auto w3 = MakeWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();

    // 未绑定：普通消息直接丢弃；仅登记的入口消息按 hash 兜底
    REQUIRE(ResolveShard(router, gb::MT_Scene_PlayerOffline, 7, 3) ==
          gb::Router::kInvalidWorkerIndex);
    REQUIRE(ResolveShard(router, gb::MT_Scene_ClientMsg, 7, 3) ==
          gb::ShardWorkerIndex(7, 3));

    // 绑定到 3 号 Worker（与 stateless hash 结果不同）：Router 必须一次投准
    router.BindSingleEntity(7, 3);
    router.FreezeEntityRoutes();
    REQUIRE(ResolveShard(router, gb::MT_Scene_PlayerOffline, 7, 3) == 3);
    REQUIRE(ResolveShard(router, kTypeChat, 7, 3) == 3);

    router.UnbindEntity(7);
    router.FreezeEntityRoutes();
    REQUIRE(ResolveShard(router, gb::MT_Scene_PlayerOffline, 7, 3) ==
          gb::Router::kInvalidWorkerIndex);
    REQUIRE(ResolveShard(router, 0, 0, 3) == 0); // uid==0 主线程
}

TEST_CASE("nats shard: 身份补全只在 uid 缺失时生效，异常安全",
          "[unit][nats][sharding]")
{
    const auto body = Body({42});
    int key_of_calls = 0;
    gb::NatsShardKeyFn key_of =
        [&](const gb::Meta&, const std::vector<uint8_t>& b) -> uint64_t {
            ++key_of_calls;
            return b.empty() ? 0 : b[0];
        };

    // Meta 已带身份：不调用补全器
    REQUIRE(gb::CompleteShardPlayerId(MakeMeta(kTypeChat, 123), body, key_of) == 123);
    REQUIRE(key_of_calls == 0);

    // 身份缺失：从 body 提取
    REQUIRE(gb::CompleteShardPlayerId(MakeMeta(kTypeChat, 0), body, key_of) == 42);
    REQUIRE(key_of_calls == 1);
    REQUIRE(gb::CompleteShardPlayerId(MakeMeta(kTypeChat, 0), {}, key_of) == 0);

    // 没有补全器 / 补全器抛异常：保持 0，交给 Router 按系统消息处理
    REQUIRE(gb::CompleteShardPlayerId(MakeMeta(kTypeChat, 0), body, {}) == 0);
    gb::NatsShardKeyFn throwing =
        [](const gb::Meta&, const std::vector<uint8_t>&) -> uint64_t {
            throw std::runtime_error("bad body");
        };
    REQUIRE(gb::CompleteShardPlayerId(MakeMeta(kTypeChat, 0), body, throwing) == 0);
}

TEST_CASE("nats shard: 组合链路 —— 同玩家同线程、多编号各进各的回调",
          "[unit][nats][sharding][router]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateless);
    auto w1 = MakeWorker(1);
    auto w2 = MakeWorker(2);
    auto w3 = MakeWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();

    // 模拟每个 Worker 在 OnStartup 各登记一次（三个槽位都有同一主题的两个编号）
    gb::NatsShardHandlerTable table;
    int chat_calls = 0, mail_calls = 0;
    std::vector<std::pair<uint32_t, size_t>> hits;
    for (size_t slot = 1; slot <= 3; ++slot)
    {
        table.RegisterType(slot, kTypeChat,
            [&, slot](const gb::Meta& m, const std::vector<uint8_t>&, const std::string&) {
                ++chat_calls;
                hits.emplace_back(m.type, slot);
            });
        table.RegisterType(slot, kTypeMail,
            [&, slot](const gb::Meta& m, const std::vector<uint8_t>&, const std::string&) {
                ++mail_calls;
                hits.emplace_back(m.type, slot);
            });
    }
    REQUIRE(table.EntryCount() == 3);

    size_t target = 0;
    const std::vector<std::pair<uint32_t, uint64_t>> inbound = {
        {kTypeChat, 7}, {kTypeMail, 7}, {kTypeChat, 10}, {kTypeMail, 10}, {kTypeChat, 7}};
    for (const auto& [type, uid] : inbound)
    {
        REQUIRE(DispatchInbound(router, table, 3, MakeMeta(type, uid),
                                Body({1}), "", target));
        REQUIRE(target == gb::ShardWorkerIndex(uid, 3));
        REQUIRE(hits.back().first == type);
        REQUIRE(hits.back().second == target); // 分发入口就在目标线程槽位执行
    }
    REQUIRE(chat_calls == 3);
    REQUIRE(mail_calls == 2);
    REQUIRE(hits.size() == 5);
    // 同一玩家（7）的 3 条消息始终落在同一线程
    const size_t worker_of_7 = gb::ShardWorkerIndex(7, 3);
    REQUIRE(hits[0].second == worker_of_7);
    REQUIRE(hits[1].second == worker_of_7);
    REQUIRE(hits[4].second == worker_of_7);
}

TEST_CASE("nats shard: 组合链路 —— Stateful 按实体表一次投准，无需二次转发",
          "[unit][nats][sharding][router]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateful);
    auto w1 = MakeWorker(1);
    auto w2 = MakeWorker(2);
    auto w3 = MakeWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();
    router.BindSingleEntity(7, 3); // hash 本应落到 2
    router.FreezeEntityRoutes();

    gb::NatsShardHandlerTable table;
    int  owner_calls = 0, other_calls = 0;
    for (size_t slot = 1; slot <= 3; ++slot)
    {
        table.RegisterType(slot, gb::MT_Scene_PlayerOffline,
            [&, slot](const gb::Meta&, const std::vector<uint8_t>&, const std::string&) {
                if (slot == 3) ++owner_calls;
                else ++other_calls;
            });
    }

    size_t target = 0;
    REQUIRE(DispatchInbound(router, table, 3,
                            MakeMeta(gb::MT_Scene_PlayerOffline, 7), {}, "", target));
    REQUIRE(target == 3);
    REQUIRE(owner_calls == 1);
    REQUIRE(other_calls == 0);

    // 未绑定玩家：Router 判定丢弃，不回退主线程、不触发任何回调
    REQUIRE_FALSE(DispatchInbound(router, table, 3,
                                MakeMeta(gb::MT_Scene_PlayerOffline, 9), {}, "", target));
    REQUIRE(target == gb::Router::kInvalidWorkerIndex);
    REQUIRE(owner_calls == 1);
    REQUIRE(other_calls == 0);
}

TEST_CASE("nats shard: 组合链路 —— Request 回包经 inbox，不被 type 表二次消费",
          "[unit][nats][sharding][router]")
{
    gb::Router router;
    router.SetPolicy(gb::Router::Policy::Stateless);
    auto w1 = MakeWorker(1);
    auto w2 = MakeWorker(2);
    auto w3 = MakeWorker(3);
    router.RegisterWorker(gb::SWT_Normal, w1);
    router.RegisterWorker(gb::SWT_Normal, w2);
    router.RegisterWorker(gb::SWT_Normal, w3);
    router.Freeze();

    gb::NatsShardHandlerTable table;
    int  handler_calls = 0;
    bool replied        = false;
    std::string seen_reply;
    size_t handler_slot = 0;

    for (size_t slot = 1; slot <= 3; ++slot)
    {
        table.RegisterType(slot, kTypeChat,
            [&, slot](const gb::Meta& m, const std::vector<uint8_t>&,
                      const std::string& r) {
                ++handler_calls;
                handler_slot = slot;
                seen_reply = r;
                // 模拟业务回包：Response 沿用请求的 type / uid / sequence
                gb::Meta response = MakeMeta(m.type, m.user_unique_id, gb::Response);
                response.sequence = m.sequence;
                // 回复发到一次性 inbox，由 OnNatsInboxMsg 唤醒发起方；
                // 这里显式验证即便它被喂回分发入口也不会被当作新请求。
                table.Dispatch(slot, response, Body({9}), "");
                replied = true;
            });
    }

    const double skipped_before = SkippedResponse();
    size_t target = 0;
    gb::Meta request = MakeMeta(kTypeChat, 7, gb::Request);
    request.sequence = 12345;
    REQUIRE(DispatchInbound(router, table, 3, request, Body({1}),
                            "_INBOX.W1.N7", target));

    REQUIRE(handler_calls == 1);
    REQUIRE(replied);
    REQUIRE(handler_slot == target);
    REQUIRE(target == gb::ShardWorkerIndex(7, 3));
    REQUIRE(seen_reply == "_INBOX.W1.N7");
    // 回包被分发层显式跳过，未再次触发业务回调
    REQUIRE(SkippedResponse() == skipped_before + 1);
}
