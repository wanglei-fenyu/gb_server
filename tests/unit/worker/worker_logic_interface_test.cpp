#include <functional>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <future>
#include <string>
#include <unordered_map>
#include <map>
#include <limits>
#include <async_simple/Executor.h>
#include <utility>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
#include <asio.hpp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <climits>
#include <iostream>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <vector>

import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/worker/worker_logic_interface_test.cpp — IWorkerLogic 生命周期契约
// ============================================================================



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
