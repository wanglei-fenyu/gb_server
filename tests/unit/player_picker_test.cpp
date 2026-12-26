// ============================================================================
// tests/unit/player_picker_test.cpp — 首次登录选址（一致性 hash + 组内负载）单测
// ============================================================================
#include "common/test_common.h"

#include "misc/player_picker.h"

#include <map>
#include <string>
#include <vector>

using gb::GameNode;
using gb::PlayerPicker;

namespace
{

gb::config::GroupDef MakeGroup(int id, int weight)
{
    gb::config::GroupDef g;
    g.id     = id;
    g.weight = weight;
    g.game   = {id};
    g.gateway = {id};
    return g;
}

std::vector<GameNode> TwoGroupNodes()
{
    return {
        GameNode{1, 1, 20, 100, true, "gb.game.1.1"},
        GameNode{1, 2, 5,  100, true, "gb.game.1.2"},
        GameNode{2, 1, 10, 100, true, "gb.game.2.1"},
    };
}

} // namespace

TEST_CASE("player_picker hash 环确定性", "[unit]")
{
    std::map<int, gb::config::GroupDef> groups;
    groups[1] = MakeGroup(1, 1);
    groups[2] = MakeGroup(2, 1);

    PlayerPicker a, b;
    std::string err;
    REQUIRE(a.Init(groups, 64, err));
    REQUIRE(b.Init(groups, 64, err));
    REQUIRE(a.RingSize() == 128);

    for (uint64_t id : {1ULL, 42ULL, 1001ULL, 99999999ULL})
    {
        CHECK(a.PickGroup(id) == b.PickGroup(id));
        const int g = a.PickGroup(id);
        CHECK((g == 1 || g == 2));
    }
    CHECK(PlayerPicker::Hash("player:1001") == PlayerPicker::Hash("player:1001"));
    CHECK(PlayerPicker::Hash("player:1001") != PlayerPicker::Hash("player:1002"));
}

TEST_CASE("player_picker 权重与扩容迁移", "[unit]")
{
    std::map<int, gb::config::GroupDef> one;
    one[1] = MakeGroup(1, 1);
    std::map<int, gb::config::GroupDef> two = one;
    two[2] = MakeGroup(2, 2); // 权重 2 → 虚拟节点更多

    PlayerPicker p1, p2;
    std::string err;
    REQUIRE(p1.Init(one, 64, err));
    REQUIRE(p2.Init(two, 64, err));
    CHECK(p1.RingSize() == 64);
    CHECK(p2.RingSize() == 192);

    int moved = 0, stayed = 0, to_new = 0;
    for (uint64_t id = 1; id <= 500; ++id)
    {
        const int before = p1.PickGroup(id);
        const int after  = p2.PickGroup(id);
        if (before == after) ++stayed;
        else { ++moved; if (after == 2) ++to_new; }
    }
    // 一致性 hash：加组只迁移部分玩家，且新组因权重 2 应拿到多数迁移
    CHECK(stayed > 0);
    CHECK(moved > 0);
    CHECK(to_new * 2 >= moved);
}

TEST_CASE("player_picker 组内选最闲且拒绝跨组/不健康/满载", "[unit]")
{
    std::map<int, gb::config::GroupDef> groups;
    groups[1] = MakeGroup(1, 1);
    groups[2] = MakeGroup(2, 1);
    PlayerPicker p;
    std::string err;
    REQUIRE(p.Init(groups, 64, err));

    // 找到落在组 1 的玩家 ID
    uint64_t id = 1;
    while (p.PickGroup(id) != 1 && id < 10000) ++id;
    REQUIRE(p.PickGroup(id) == 1);

    auto nodes = TwoGroupNodes();
    GameNode out;
    REQUIRE(p.PickGame(id, nodes, out, err));
    CHECK(out.group == 1);
    CHECK(out.instance == 2); // 5/100 < 20/100
    CHECK(out.subject == "gb.game.1.2");

    SECTION("跳过不健康与满载实例")
    {
        nodes[1].healthy = false;
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 1);
        nodes[0].load = 100; // 满载
        CHECK_FALSE(p.PickGame(id, nodes, out, err));
        CHECK(err.find("无可用") != std::string::npos);
    }
    SECTION("比例相同选实例号小的")
    {
        nodes[0].load = 5;
        REQUIRE(p.PickGame(id, nodes, out, err));
        CHECK(out.instance == 1);
    }
    SECTION("只有别的组节点时失败")
    {
        std::vector<GameNode> other{GameNode{2, 1, 0, 100, true, "gb.game.2.1"}};
        CHECK_FALSE(p.PickGame(id, other, out, err));
    }
}

TEST_CASE("player_picker 未初始化与非法参数", "[unit]")
{
    PlayerPicker p;
    CHECK(p.PickGroup(1) == -1);
    GameNode out;
    std::string err;
    CHECK_FALSE(p.PickGame(1, TwoGroupNodes(), out, err));

    std::map<int, gb::config::GroupDef> empty;
    CHECK_FALSE(p.Init(empty, 64, err));
    std::map<int, gb::config::GroupDef> one;
    one[1] = MakeGroup(1, 1);
    CHECK_FALSE(p.Init(one, 0, err));
}
