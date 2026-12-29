#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string_view>
#include <climits>
#include <map>
#include <iostream>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <unordered_map>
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
#include <cstring>
#include <thread>
#include <vector>
#include <cstddef>
#include <cstdlib>

import gb.base.buffer;
import gb.test.common;

// ============================================================================
// tests/unit/buffer/buffer_pool_test.cpp — TranBufPool 块布局与引用计数
// ============================================================================



TEST_CASE("tran_buf_pool: 块大小/容量随 factor 指数增长", "[unit][bufpool]")
{
    for (int factor = 0; factor <= 9; ++factor)
    {
        void* p = gb::TranBufPool::malloc(factor);
        REQUIRE(p != nullptr);
        const int expected = static_cast<int>(64u << factor);
        REQUIRE(gb::TranBufPool::block_size(p) == expected);
        REQUIRE(gb::TranBufPool::capacity(p) == expected - static_cast<int>(sizeof(int) * 2));

        // 数据区可写满 capacity 且不污染元数据
        std::memset(p, 0xAB, static_cast<size_t>(gb::TranBufPool::capacity(p)));
        REQUIRE(gb::TranBufPool::block_size(p) == expected);
        gb::TranBufPool::free(p);
    }
    void* p = gb::TranBufPool::malloc();
    REQUIRE(gb::TranBufPool::block_size(p) == 64);
    gb::TranBufPool::free(p);
}

TEST_CASE("tran_buf_pool: add_ref/free 写时复制语义", "[unit][bufpool]")
{
    void* p = gb::TranBufPool::malloc(2);
    REQUIRE(p != nullptr);
    std::memcpy(p, "abc", 3);

    gb::TranBufPool::add_ref(p);            // ref = 2
    gb::TranBufPool::free(p);               // ref = 1，块仍存活
    REQUIRE(std::memcmp(p, "abc", 3) == 0);
    REQUIRE(gb::TranBufPool::block_size(p) == 256);

    gb::TranBufPool::add_ref(p);            // ref = 2
    gb::TranBufPool::add_ref(p);            // ref = 3
    gb::TranBufPool::free(p);
    gb::TranBufPool::free(p);
    REQUIRE(std::memcmp(p, "abc", 3) == 0);
    gb::TranBufPool::free(p);               // ref = 0，真正释放
}

TEST_CASE("tran_buf_pool: 并发 add_ref/free 不提前释放", "[unit][bufpool]")
{
    constexpr int kThreads = 4;
    constexpr int kLoops = 500;
    void* p = gb::TranBufPool::malloc(1);
    REQUIRE(p != nullptr);
    std::memset(p, 0x5A, 8);

    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
    {
        ts.emplace_back([p] {
            for (int i = 0; i < kLoops; ++i)
            {
                gb::TranBufPool::add_ref(p);
                gb::TranBufPool::free(p);
            }
        });
    }
    for (auto& t : ts) t.join();
    REQUIRE(gb::TranBufPool::block_size(p) == 128);
    gb::TranBufPool::free(p);
}
