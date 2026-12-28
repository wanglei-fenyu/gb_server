// ============================================================================
// tests/unit/server/slice_worker_table_test.cpp — scene 片 ID → Worker 全局映射表
// ============================================================================
#include "common/test_common.h"

#include "slice_worker_table.h"
#include "worker/sharding.h" // kMaxShardWorkers 上限边界用例需要

#include <cstdint>
#include <thread>
#include <vector>

namespace
{

struct Fixture
{
    gb::SliceWorkerTable& table = gb::SliceWorkerTable::Instance();

    explicit Fixture(size_t workers) { table.Init(workers); }
    ~Fixture() { table.Clear(); }
};

} // namespace

TEST_CASE("slice worker table: 首次登记确定性且之后查表不漂移", "[unit][scene][slice]")
{
    Fixture fix(4);
    auto& t = fix.table;
    REQUIRE(t.WorkerCount() == 4);
    REQUIRE(t.Size() == 0);
    REQUIRE(t.Lookup(100) == 0); // 只查不登记

    // 首次进入携带 slice_id → 由 Pick 的选址策略确定性登记。
    // 这里只锁契约（范围 + 后续稳定性），不锁具体取模数值，便于替换策略。
    const uint32_t w = t.Resolve(100);
    REQUIRE(w >= 1);
    REQUIRE(w <= 4);
    REQUIRE(t.Lookup(100) == w);
    REQUIRE(t.Size() == 1);

    // 之后一律查表：重复 Resolve 不改变归属
    for (int i = 0; i < 8; ++i)
        REQUIRE(t.Resolve(100) == w);
    REQUIRE(t.Size() == 1);

    // 多个片可落到同一个 Worker（一个 worker 托管多片）
    REQUIRE(t.Resolve(100 + 4) == w);
    REQUIRE(t.Size() == 2);

    // 无效片 ID 不登记
    REQUIRE(t.Resolve(0) == 0);
    REQUIRE(t.Lookup(0) == 0);
    REQUIRE(t.Size() == 2);
}

TEST_CASE("slice worker table: 无 Worker / 单 Worker 边界", "[unit][scene][slice]")
{
    {
        Fixture fix(0);
        auto& t = fix.table;
        REQUIRE(t.WorkerCount() == 0);
        REQUIRE(t.Resolve(7) == 0); // 主线程
        REQUIRE(t.Size() == 0);
        REQUIRE_FALSE(t.Rebind(7, 1));
        REQUIRE_FALSE(t.Release(7));
    }
    {
        Fixture fix(1);
        auto& t = fix.table;
        REQUIRE(t.Resolve(1) == 1);
        REQUIRE(t.Resolve(2) == 1);
        REQUIRE(t.Size() == 2);
        REQUIRE_FALSE(t.Rebind(1, 2));  // 越界
        REQUIRE_FALSE(t.Rebind(1, 0));
    }
}

TEST_CASE("slice worker table: 显式改绑与释放（迁移 / 片销毁）", "[unit][scene][slice]")
{
    Fixture fix(4);
    auto& t = fix.table;
    const uint32_t original = t.Resolve(77);
    REQUIRE(original != 0);

    const uint32_t target = original == 4 ? 1 : original + 1;
    REQUIRE(t.Rebind(77, target));
    REQUIRE(t.Resolve(77) == target); // 查表返回改绑后的值，不再取模
    REQUIRE(t.Lookup(77) == target);

    REQUIRE(t.Release(77));
    REQUIRE_FALSE(t.Release(77));
    REQUIRE(t.Lookup(77) == 0);
    // 释放后再次进入按 Pick 策略重新登记，结果仍稳定
    REQUIRE(t.Resolve(77) == original);
}

TEST_CASE("slice worker table: Init 重新拓扑时清表并钳制上限", "[unit][scene][slice]")
{
    Fixture fix(gb::kMaxShardWorkers + 8);
    auto& t = fix.table;
    REQUIRE(t.WorkerCount() == gb::kMaxShardWorkers);

    const uint32_t w = t.Resolve(12345);
    REQUIRE(w >= 1);
    REQUIRE(w <= gb::kMaxShardWorkers);
    REQUIRE(t.Size() == 1);

    t.Init(2); // 重新拓扑，旧映射失效
    REQUIRE(t.Size() == 0);
    REQUIRE(t.WorkerCount() == 2);
    REQUIRE(t.Resolve(12345) >= 1);
    REQUIRE(t.Resolve(12345) <= 2);
}

TEST_CASE("slice worker table: 并发首次登记同一片结果一致", "[unit][scene][slice]")
{
    Fixture fix(8);
    auto& t = fix.table;
    constexpr uint64_t kSlice = 987654321ull;

    std::vector<uint32_t> results(16, 0);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < results.size(); ++i)
    {
        threads.emplace_back([&t, &results, i]() { results[i] = t.Resolve(kSlice); });
    }
    for (auto& th : threads)
        th.join();

    REQUIRE(t.Size() == 1);
    REQUIRE(t.Lookup(kSlice) != 0);
    for (uint32_t w : results)
        REQUIRE(w == t.Lookup(kSlice));
}
