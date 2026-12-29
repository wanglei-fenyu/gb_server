#include "gb_base_prelude.h"
import gb.net.io;

// ============================================================================
// tests/unit/network/io/io_service_pool_test.cpp — IO 池只读与轮询接口
// ============================================================================
#include "common/test_common.h"


#include <set>

TEST_CASE("io_service_pool: 构造按 workerNum 创建且查询一致", "[unit][iopool]")
{
    gb::IoServicePool pool(3);
    REQUIRE(pool.GetWorkerCount() == 3);
    REQUIRE(pool.Workers().size() == 3);
    for (int i = 0; i < 3; ++i)
    {
        auto w = pool.GetWorker(i);
        REQUIRE(w != nullptr);
        REQUIRE(w == pool.Workers()[static_cast<size_t>(i)]);
        REQUIRE_FALSE(w->IsShuttingDown());
        REQUIRE(w->GetWorkerId() == 0); // 未 Run 时无线程 id
        REQUIRE(pool.GetWorkerById(0) == nullptr); // worker_map 在 Run 时才填充
    }
    REQUIRE(pool.GetWorker(-1) == nullptr);
    REQUIRE(pool.GetWorker(3) == nullptr);
}

TEST_CASE("io_service_pool: GetIoService 轮询覆盖全部 worker", "[unit][iopool]")
{
    gb::IoServicePool pool(4);
    std::set<int> seen;
    for (int i = 0; i < 12; ++i)
    {
        auto [idx, io] = pool.GetIoService();
        REQUIRE(idx >= 0);
        REQUIRE(idx < 4);
        seen.insert(idx);
        (void)io;
    }
    REQUIRE(seen.size() == 4); // 每 4 次一轮，覆盖全部下标
}
