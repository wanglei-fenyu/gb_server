#include "gb_base_prelude.h"
import gb.net.io;

// ============================================================================
// tests/unit/misc/process_io_context_test.cpp — 进程级共享 IO 池注册表未注册态
// ============================================================================
#include "common/test_common.h"


TEST_CASE("process_io_context: 未注册时 HasPool/TryGet 与 Clear 幂等", "[unit][ioctx]")
{
    gb::ProcessIoContext::Clear();
    REQUIRE_FALSE(gb::ProcessIoContext::HasPool());
    REQUIRE(gb::ProcessIoContext::TryGet() == nullptr);

    // 重复 Clear 不应崩溃或改变状态
    gb::ProcessIoContext::Clear();
    gb::ProcessIoContext::Clear();
    REQUIRE_FALSE(gb::ProcessIoContext::HasPool());
    REQUIRE(gb::ProcessIoContext::TryGet() == nullptr);
}
