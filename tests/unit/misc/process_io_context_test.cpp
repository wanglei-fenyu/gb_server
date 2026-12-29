#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <functional>
#include <concurrentqueue.h>
#include <map>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <memory>
#include <unordered_map>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>
#include <climits>
#include <iostream>
#include <string.h>
#include <deque>
#include <ikcp.h>
#include <spdlog/spdlog.h>
#include <source_location>
#include <utility>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <sol/sol.hpp>
#include <math.h>
#include <array>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/unit/misc/process_io_context_test.cpp — 进程级共享 IO 池注册表未注册态
// ============================================================================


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
