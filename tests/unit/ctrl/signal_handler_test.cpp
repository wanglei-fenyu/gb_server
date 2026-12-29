#include "gb_base_prelude.h"
import gb.base.ctrl;

// ============================================================================
// tests/unit/ctrl/signal_handler_test.cpp — 信号注册生命周期（不真的发信号）
// ============================================================================
#include "common/test_common.h"


TEST_CASE("signal_handler: Initialize/Cleanup 幂等且标志复位", "[unit][signal]")
{
    {
        gb::SignalHandler h;
        REQUIRE(h.Initialize([](gb::SignalHandler::SignalType) {}));
        REQUIRE(h.Initialize([](gb::SignalHandler::SignalType) {})); // 重复 Initialize 走已初始化分支
        REQUIRE_FALSE(gb::SignalHandler::IsSignalReceived());
        h.Cleanup();
        h.Cleanup(); // 重复 Cleanup 直接返回
    }
    REQUIRE_FALSE(gb::SignalHandler::IsSignalReceived());
}
