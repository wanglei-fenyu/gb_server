#include <asio.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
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
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <set>
#include <cstddef>

import gb.net.io;
import gb.test.common;

// ============================================================================
// tests/unit/network/io/io_service_pool_test.cpp — IO 池只读与轮询接口
// ============================================================================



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
