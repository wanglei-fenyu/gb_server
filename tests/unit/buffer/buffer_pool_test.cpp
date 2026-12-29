#include "gb_base_prelude.h"
import gb.base.buffer;

// ============================================================================
// tests/unit/buffer/buffer_pool_test.cpp — TranBufPool 块布局与引用计数
// ============================================================================
#include "common/test_common.h"


#include <cstring>
#include <thread>
#include <vector>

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
