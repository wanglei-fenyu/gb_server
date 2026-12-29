#include "gb_base_prelude.h"
import gb.runtime.worker;

// ============================================================================
// tests/unit/worker/worker_logic_interface_test.cpp — IWorkerLogic 生命周期契约
// ============================================================================
#include "common/test_common.h"


#include <vector>

namespace
{
struct RecordingLogic : gb::IWorkerLogic
{
    std::vector<int> calls;
    int OnStartup() override { calls.push_back(1); return 0; }
    int OnUpdate(float) override { calls.push_back(2); return 0; }
    int OnTick(float) override { calls.push_back(3); return 0; }
    int OnCleanup() override { calls.push_back(4); return 0; }
};
}

TEST_CASE("worker_logic: 四个生命周期钩子可按接口调用", "[unit][workerlogic]")
{
    RecordingLogic logic;
    gb::IWorkerLogic& iface = logic;
    REQUIRE(iface.OnStartup() == 0);
    REQUIRE(iface.OnUpdate(0.016f) == 0);
    REQUIRE(iface.OnTick(1.0f) == 0);
    REQUIRE(iface.OnCleanup() == 0);
    REQUIRE(logic.calls == std::vector<int>{1, 2, 3, 4});

    // 通过基类指针析构派生对象是安全的（虚析构）
    gb::IWorkerLogic* p = new RecordingLogic();
    REQUIRE(p->OnStartup() == 0);
    delete p;
}
