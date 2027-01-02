#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

import gb.contracts;
import gb.test.common;

TEST_CASE("db owner rendezvous 选择固定向量", "[unit][contracts]")
{
    using gb::contracts::RankDbOwners;
    using gb::contracts::SelectDbOwner;

    CHECK(SelectDbOwner(1, {1, 2, 3}) == 2);
    CHECK(SelectDbOwner(1, {1, 2, 3, 4, 5}) == 2);
    CHECK(RankDbOwners(1, {1, 2, 3, 4, 5}) == std::vector<int>{2, 1, 5, 4, 3});

    CHECK(SelectDbOwner(123456789, {1, 2, 3, 4, 5}) == 2);
    CHECK(RankDbOwners(123456789, {1, 2, 3, 4, 5}) == std::vector<int>{2, 1, 5, 4, 3});

    // 低 10 位为 0 的 Snowflake ID（分片修复时使用的同类样例）
    CHECK(SelectDbOwner(132651755036083200ULL, {1, 2, 3, 4, 5}) == 3);
    CHECK(RankDbOwners(132651755036083200ULL, {1, 2, 3, 4, 5}) == std::vector<int>{3, 2, 1, 4, 5});
    CHECK(SelectDbOwner(132651755036084224ULL, {1, 2, 3, 4, 5}) == 3);
    CHECK(RankDbOwners(132651755036084224ULL, {1, 2, 3, 4, 5}) == std::vector<int>{3, 1, 5, 4, 2});

    // 输入顺序不影响结果；非法/重复实例被忽略
    CHECK(RankDbOwners(1, {5, 3, 2, 4, 1, 2, 0, -1}) == std::vector<int>{2, 1, 5, 4, 3});
    CHECK(SelectDbOwner(1, {}) == 0);
    CHECK(SelectDbOwner(1, {0, -1}) == 0);
}
