#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <set>
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <memory>
#include <unordered_map>
#include <async_simple/coro/Lazy.h>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <tuple>
#include <type_traits>
#include <chrono>
#include <array>
#include <unordered_set>
#include <coroutine>
#include <cassert>
#include <shared_mutex>
#include <future>
#include <limits>
#include <async_simple/Executor.h>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <cstdio>
#include <climits>
#include <iostream>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <math.h>
#include <list>
#include <system_error>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <catch2/catch_test_macros.hpp>
#include <thread>
#include <vector>

import gb.contracts;
import gb.net.io;
import gb.runtime.network;
import gb.runtime.router;
import gb.runtime.worker;

// tests/unit/network/route_test.cpp — 由 test/unit_test 迁入（统一 [unit] tag，覆盖细粒度回归）
// route_test.cpp — 路由模块单元测试：实体路由、服务路由、RPC 序列号
//
// 所有测试不依赖 App/Worker/Lua 初始化，可在 UNIT_TEST_HEADLESS 子进程中独立运行。
//



using namespace gb;

// ============================================================
// LockFreeRouteTable — 无锁实体路由表核心操作
// ============================================================

TEST_CASE("route: 空表 Lookup 返回 kInvalidWorker", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    REQUIRE(table.Lookup(0) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(UINT64_MAX) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.IsEmpty() == true);
}

TEST_CASE("route: Bind 单例并能 Lookup", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(100, 101, 1);
    table.Freeze();
    REQUIRE(table.Lookup(100) == 1);
    REQUIRE(table.Lookup(99) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(101) == LockFreeRouteTable::kInvalidWorker);
}

TEST_CASE("route: Bind 区间并在区间内查找", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(100, 200, 2);
    table.Freeze();
    for (uint64_t e = 100; e < 200; e++)
        REQUIRE(table.Lookup(e) == 2);
}

TEST_CASE("route: Bind 区间区间外返回 Invalid", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(100, 200, 2);
    table.Freeze();
    REQUIRE(table.Lookup(99) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(200) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(999) == LockFreeRouteTable::kInvalidWorker);
}

TEST_CASE("route: 重叠 Bind 覆盖旧条目", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;

    // 先绑大区间
    table.Bind(0, 1000, 1);
    table.Freeze();
    REQUIRE(table.Lookup(500) == 1);

    // 再绑小区间覆盖中间部分
    table.Bind(400, 600, 2);
    table.Freeze();
    REQUIRE(table.Lookup(300) == 1);   // 左段保留原 worker
    REQUIRE(table.Lookup(500) == 2);   // 中间被覆盖
    REQUIRE(table.Lookup(700) == 1);   // 右段保留原 worker
}

TEST_CASE("route: Unbind 移除单例", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(100, 101, 1);
    table.Freeze();
    REQUIRE(table.Lookup(100) == 1);

    table.Unbind(100);
    table.Freeze();
    REQUIRE(table.Lookup(100) == LockFreeRouteTable::kInvalidWorker);
}

TEST_CASE("route: Unbind 从区间中间拆分", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(0, 10, 1);
    table.Freeze();

    // Unbind entity 5 → 应该拆成 [0,5) 和 [6,10)
    table.Unbind(5);
    table.Freeze();

    REQUIRE(table.Lookup(4) == 1);
    REQUIRE(table.Lookup(5) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(6) == 1);
}

TEST_CASE("route: Unbind 区间开头", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(0, 10, 1);
    table.Freeze();

    table.Unbind(0);
    table.Freeze();
    REQUIRE(table.Lookup(0) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(table.Lookup(1) == 1);
}

TEST_CASE("route: Unbind 区间末尾", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;
    table.Bind(0, 10, 1);
    table.Freeze();

    table.Unbind(9);
    table.Freeze();
    REQUIRE(table.Lookup(8) == 1);
    REQUIRE(table.Lookup(9) == LockFreeRouteTable::kInvalidWorker);
}

TEST_CASE("route: Freeze 发布多条目变更", "[unit][route][lockfree]")
{
    LockFreeRouteTable table;

    table.Bind(10, 20, 1);
    table.Bind(30, 40, 2);
    table.Bind(50, 60, 3);
    table.Freeze();

    REQUIRE(table.Lookup(15) == 1);
    REQUIRE(table.Lookup(35) == 2);
    REQUIRE(table.Lookup(55) == 3);
    REQUIRE(table.Lookup(25) == LockFreeRouteTable::kInvalidWorker);
}

// ============================================================
// RouteTable — 服务路由类型解析
// ============================================================

TEST_CASE("route: 默认 resolver 返回 SWT_Normal", "[unit][route][routetable]")
{
    RouteTable table;
    // 未设置 resolver → 默认返回 SWT_Normal
    REQUIRE(table.ResolveServiceWorkerType(MT_Login) == SWT_Normal);
    REQUIRE(table.ResolveServiceWorkerType(static_cast<uint32_t>(10000)) == SWT_Normal);
    REQUIRE(table.ResolveServiceWorkerType(static_cast<uint32_t>(99999)) == SWT_Normal);
}

TEST_CASE("route: 自定义 resolver 映射消息类型", "[unit][route][routetable]")
{
    RouteTable table;
    table.SetServiceTypeResolver([](uint32_t type) -> ServiceWorkerType {
        if (type >= 10000 && type < 20000) return SWT_AI;
        if (type >= 20000 && type < 30000) return SWT_Navigation;
        return SWT_Normal;
    });

    REQUIRE(table.ResolveServiceWorkerType(MT_Login) == SWT_Normal);
    REQUIRE(table.ResolveServiceWorkerType(static_cast<uint32_t>(10001)) == SWT_AI);
    REQUIRE(table.ResolveServiceWorkerType(static_cast<uint32_t>(20001)) == SWT_Navigation);
}

TEST_CASE("route: RegisterWorker + GetWorker 一对一", "[unit][route][routetable]")
{
    RouteTable table;
    std::shared_ptr<Worker> empty;
    table.RegisterWorker(SWT_Normal, empty);

    auto workers = table.GetWorker(SWT_Normal);
    REQUIRE(workers.size() == 1);
    REQUIRE(workers[0].expired());

    table.Freeze();
    auto workers_frozen = table.GetWorker(SWT_Normal);
    REQUIRE(workers_frozen.size() == 1);
    REQUIRE(workers_frozen[0].expired());
}

TEST_CASE("route: RegisterWorker 多 worker 注册", "[unit][route][routetable]")
{
    RouteTable table;
    std::shared_ptr<Worker> w1, w2, w3;
    table.RegisterWorker(SWT_Normal, w1);
    table.RegisterWorker(SWT_Normal, w2);
    table.RegisterWorker(SWT_AI, w3);

    REQUIRE(table.GetWorker(SWT_Normal).size() == 2);
    REQUIRE(table.GetWorker(SWT_AI).size() == 1);
    REQUIRE(table.GetWorker(SWT_Navigation).size() == 0);

    table.Freeze();
    REQUIRE(table.GetWorker(SWT_Normal).size() == 2);
    REQUIRE(table.GetWorker(SWT_AI).size() == 1);
    REQUIRE(table.GetWorker(SWT_Navigation).size() == 0);
}

TEST_CASE("route: GetWorkerRef zero-copy after freeze", "[unit][route][routetable]")
{
    RouteTable table;
    std::shared_ptr<Worker> w1;
    table.RegisterWorker(SWT_Normal, w1);

    REQUIRE(table.GetWorkerRef(SWT_Normal) == nullptr);

    table.Freeze();
    auto* ref = table.GetWorkerRef(SWT_Normal);
    REQUIRE(ref != nullptr);
    REQUIRE(ref->size() == 1);
    REQUIRE(table.GetWorkerRef(SWT_Navigation) == nullptr);
}

TEST_CASE("route: ResolveServiceWorkerType frozen path", "[unit][route][routetable]")
{
    RouteTable table;
    table.SetServiceTypeResolver([](uint32_t type) -> ServiceWorkerType {
        if (type >= 10000 && type < 20000) return SWT_AI;
        return SWT_Normal;
    });
    table.Freeze();

    REQUIRE(table.ResolveServiceWorkerType(MT_Login) == SWT_Normal);
    REQUIRE(table.ResolveServiceWorkerType(static_cast<uint32_t>(10001)) == SWT_AI);
}

// ============================================================
// Router — 实体路由 + 服务路由调度
// ============================================================

TEST_CASE("route: Router::GetEntityExecutor 未绑定丢弃（Stateful）", "[unit][route][router]")
{
    Router router;
    router.SetPolicy(Router::Policy::Stateful);

    // Stateful + 未绑定 + 无 workers → hash 返回空 executor（丢弃）
    auto exec = router.GetExecutor(/*type=*/0, /*user_unique_id=*/42);
    REQUIRE(exec.HasWorker() == false);

    // 绑定到不存在的 worker index（9999）→ worker 不存在，丢弃
    router.BindEntity(10, 20, 9999);
    router.FreezeEntityRoutes();
    exec = router.GetExecutor(/*type=*/0, /*user_unique_id=*/15);
    REQUIRE(exec.HasWorker() == false);
    REQUIRE(router.GetEntityRouteTable().Lookup(15) == 9999);
}

TEST_CASE("route: Router::GetServiceExecutor user_unique_id==0 路由到 main_worker_", "[unit][route][router]")
{
    Router router;
    // user_unique_id == 0：系统消息 → main_worker_（即使没有注册任何 Worker）。
    // gb_tests 默认 headless、不初始化 App/Worker：此时 main worker 不存在，
    // 验证"无 main worker 则丢弃"这一分支；若运行在已初始化 main worker 的
    // 环境（如旧 unit_test 正常模式 / GB_TEST_MAIN_WORKER=1），则验证路由分支。
    auto exec = router.GetServiceExecutor(MT_Login, 0);
    if (gb::WorkerManager::Instance()->GetMainWorker())
        REQUIRE(exec.HasWorker() == true);
    else
        REQUIRE_FALSE(exec.HasWorker());
}

TEST_CASE("route: Router::GetExecutor(Stateful) user_unique_id==0 路由到 main_worker_", "[unit][route][router]")
{
    Router router;
    router.SetPolicy(Router::Policy::Stateful);
    // Stateful 下 user_unique_id == 0 也走 main_worker_；headless 环境无 main worker 则丢弃
    const bool has_main = gb::WorkerManager::Instance()->GetMainWorker() != nullptr;
    REQUIRE(router.GetExecutor(/*type=*/0, /*user_unique_id=*/0).HasWorker() == has_main);
}

TEST_CASE("route: Router::Bind→Freeze→GetExecutor(Stateful) 验证路由表", "[unit][route][router]")
{
    Router router;
    router.SetPolicy(Router::Policy::Stateful);

    router.BindEntity(100, 200, 99);
    router.BindEntity(300, 400, 88);
    router.FreezeEntityRoutes();

    // 未绑定的 entity → 无 workers，丢弃
    REQUIRE(router.GetExecutor(/*type=*/0, /*user_unique_id=*/250).HasWorker() == false);
    REQUIRE(router.GetExecutor(/*type=*/0, /*user_unique_id=*/500).HasWorker() == false);

    // 已绑定但 worker index 99/88 不存在 → 丢弃
    REQUIRE(router.GetExecutor(/*type=*/0, /*user_unique_id=*/150).HasWorker() == false);
    REQUIRE(router.GetExecutor(/*type=*/0, /*user_unique_id=*/350).HasWorker() == false);

    // 验证路由表内容正确（不经过 WorkerManager）
    const auto& tbl = router.GetEntityRouteTable();
    REQUIRE(tbl.Lookup(150) == 99);
    REQUIRE(tbl.Lookup(350) == 88);
    REQUIRE(tbl.Lookup(250) == LockFreeRouteTable::kInvalidWorker);
    REQUIRE(tbl.Lookup(100) == 99);
    REQUIRE(tbl.Lookup(199) == 99);
    REQUIRE(tbl.Lookup(300) == 88);
    REQUIRE(tbl.Lookup(399) == 88);
}

// ============================================================
// SequenceId — RPC 序列号编解码
// ============================================================

TEST_CASE("route: SequenceId 编解码往返", "[unit][route][sequence]")
{
    SequenceId sid;
    sid.index = 3;
    sid.seq   = 42;

    uint64_t encoded = sid.value;

    SequenceId decoded;
    decoded.value = encoded;

    REQUIRE(decoded.index == 3);
    REQUIRE(decoded.seq == 42);
}

TEST_CASE("route: SequenceId 零值", "[unit][route][sequence]")
{
    SequenceId sid;
    sid.value = 0;
    REQUIRE(sid.index == 0);
    REQUIRE(sid.seq == 0);
}

TEST_CASE("route: SequenceId 边界值", "[unit][route][sequence]")
{
    SequenceId sid;
    sid.index = 0xFFFFFFFF;
    sid.seq   = 0xFFFFFFFF;
    REQUIRE(sid.value == 0xFFFFFFFFFFFFFFFFULL);

    SequenceId sid2;
    sid2.index = 0xFFFFFFFF;
    sid2.seq   = 0;
    // GCC/Clang: 第一个声明的 index 在低 32 位
    REQUIRE(sid2.value == 0xFFFFFFFFULL);
}

TEST_CASE("route: SequenceId worker_index 编码偏移", "[unit][route][sequence]")
{
    // GCC/Clang bitfield 布局：index 在低 32 位，seq 在高 32 位
    SequenceId sid;
    sid.index = 5;
    sid.seq   = 0;
    REQUIRE(sid.value == 5);

    sid.index = 0;
    sid.seq   = 5;
    REQUIRE(sid.value == static_cast<uint64_t>(5) << 32);

    sid.index = 7;
    sid.seq   = 99;
    REQUIRE(sid.value == ((static_cast<uint64_t>(99) << 32) | 7));
}

// ============================================================
// Meta / MsgMode — 消息头结构
// ============================================================

TEST_CASE("route: Meta 默认构造各字段为零", "[unit][route][meta]")
{
    Meta meta;
    REQUIRE(meta.mode == Msg);
    REQUIRE(meta.user_unique_id == 0);
    REQUIRE(meta.type == 0);
    REQUIRE(meta.compress_type == CompressTypeNone);
    REQUIRE(meta.method == 0);
    REQUIRE(meta.sequence == 0);
}

TEST_CASE("route: MsgMode 枚举值定义", "[unit][route][meta]")
{
    REQUIRE(Msg == 0);
    REQUIRE(Request == 1);
    REQUIRE(Response == 2);
}

TEST_CASE("route: Meta 手工构造完整验证", "[unit][route][meta]")
{
    Meta meta;
    meta.mode = Request;
    meta.user_unique_id = 12345;
    meta.type = 10001;
    meta.compress_type = CompressTypeNone;
    meta.method = 0xDEADBEEF;
    meta.sequence = 0xABCD000000000042ULL;

    REQUIRE(meta.mode == Request);
    REQUIRE(meta.user_unique_id == 12345);
    REQUIRE(meta.type == 10001);
    REQUIRE(meta.compress_type == CompressTypeNone);
    REQUIRE(meta.method == 0xDEADBEEF);
    REQUIRE(meta.sequence == 0xABCD000000000042ULL);
}
