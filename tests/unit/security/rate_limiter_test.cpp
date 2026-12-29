#include "gb_base_prelude.h"
import gb.base.security;

#include "common/test_common.h"
#include <string>

using gb::security::FixedWindowLimiter;

TEST_CASE("rate_limiter: 固定窗口内放行 limit 次后拒绝", "[unit][security]")
{
    FixedWindowLimiter limiter;
    for (int i = 0; i < 3; ++i)
        REQUIRE(limiter.Allow("k", 1000, 3, 60000));
    REQUIRE_FALSE(limiter.Allow("k", 1000, 3, 60000));
    REQUIRE_FALSE(limiter.Allow("k", 60999, 3, 60000));
}

TEST_CASE("rate_limiter: 窗口滚动后重新计数", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("k", 1000, 2, 1000));
    REQUIRE(limiter.Allow("k", 1500, 2, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 1999, 2, 1000));
    // now - window_start >= window_ms 视为新窗口
    REQUIRE(limiter.Allow("k", 2000, 2, 1000));
    REQUIRE(limiter.Allow("k", 2001, 2, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 2002, 2, 1000));
}

TEST_CASE("rate_limiter: 不同 key 互不影响", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("ip:1.1.1.1", 0, 1, 60000));
    REQUIRE_FALSE(limiter.Allow("ip:1.1.1.1", 0, 1, 60000));
    REQUIRE(limiter.Allow("ip:2.2.2.2", 0, 1, 60000));
    REQUIRE(limiter.Allow("user:alice", 0, 1, 60000));
}

TEST_CASE("rate_limiter: Prune 清理过期窗口", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE(limiter.Allow("a", 0, 5, 1000));
    REQUIRE(limiter.Allow("b", 500, 5, 1000));
    REQUIRE(limiter.Allow("c", 1500, 5, 1000));
    REQUIRE(limiter.Size() == 3);

    limiter.Prune(1500, 1000); // a 过期(>=1000)，b 仍有效(1000<1000? 1500-500=1000 -> 过期)
    REQUIRE(limiter.Size() == 1);
    REQUIRE(limiter.Allow("a", 1500, 5, 1000)); // 清理后重新计数
}

TEST_CASE("rate_limiter: 条目数有界（max_keys 超限时清理/重置）", "[unit][security]")
{
    FixedWindowLimiter limiter(4);
    for (int i = 0; i < 4; ++i)
        REQUIRE(limiter.Allow("k" + std::to_string(i), 0, 10, 1000));
    REQUIRE(limiter.Size() == 4);

    // 未过期时超限：整体重置后插入新 key，容量保持有界
    REQUIRE(limiter.Allow("k9", 10, 10, 1000));
    REQUIRE(limiter.Size() <= 4);

    // 窗口过期后：清理过期条目，容量保持有界
    REQUIRE(limiter.Allow("k10", 5000, 10, 1000));
    limiter.Prune(5000, 1000);
    REQUIRE(limiter.Size() == 1);
}

TEST_CASE("rate_limiter: 非法参数拒绝且 Reset 清空", "[unit][security]")
{
    FixedWindowLimiter limiter;
    REQUIRE_FALSE(limiter.Allow("", 0, 1, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 0, 0, 1000));
    REQUIRE_FALSE(limiter.Allow("k", 0, 1, 0));
    REQUIRE(limiter.Size() == 0);

    REQUIRE(limiter.Allow("k", 0, 5, 1000));
    limiter.Reset();
    REQUIRE(limiter.Size() == 0);
}
