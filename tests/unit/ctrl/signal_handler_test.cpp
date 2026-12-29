#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <functional>
#include <memory>
#include <mutex>
#include <asio.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

import gb.base.ctrl;
import gb.test.common;

// ============================================================================
// tests/unit/ctrl/signal_handler_test.cpp — 信号注册生命周期（不真的发信号）
// ============================================================================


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
