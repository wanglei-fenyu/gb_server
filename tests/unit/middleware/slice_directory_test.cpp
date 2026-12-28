// ============================================================================
// tests/unit/middleware/slice_directory_test.cpp — 片 ID 与 /gb/slices/ 归属快照纯逻辑
// ============================================================================
#include "common/test_common.h"

#include "middleware/etcd/slice_directory.h"

#include <cstdint>
#include <string>
#include <vector>

TEST_CASE("slice: 片 ID 位域往返与边界", "[unit][middleware][slice]")
{
    using gb::SliceId;
    using gb::SliceType;

    REQUIRE(SliceId::kTypeBits + SliceId::kScopeBits + SliceId::kLocalBits == 64);
    REQUIRE_FALSE(SliceId::IsValid(0));
    REQUIRE(SliceId::IsValid(1));

    const uint64_t id = SliceId::Compose(SliceType::WorldRegion, 42, 0xABCDEF123ull);
    REQUIRE(SliceId::TypeOf(id) == SliceType::WorldRegion);
    REQUIRE(SliceId::ScopeOf(id) == 42);
    REQUIRE(SliceId::LocalOf(id) == 0xABCDEF123ull);
    REQUIRE(SliceId::IsValid(id));

    // 高位截断：scope / local 只保留各自位宽，不侵入相邻字段
    const uint64_t clipped = SliceId::Compose(SliceType::Room, SliceId::kScopeMask + 7,
                                              SliceId::kLocalMask + 9);
    REQUIRE(SliceId::TypeOf(clipped) == SliceType::Room);
    REQUIRE(SliceId::ScopeOf(clipped) == 6); // (2^20 - 1 + 7) & mask = 6
    REQUIRE(SliceId::LocalOf(clipped) == 8); // (2^36 - 1 + 9) & mask = 8

    REQUIRE(SliceId::IsKnownType(1));
    REQUIRE(SliceId::IsKnownType(4));
    REQUIRE_FALSE(SliceId::IsKnownType(0));
    REQUIRE_FALSE(SliceId::IsKnownType(5));
}

TEST_CASE("slice: 归属键与片 ID 互转", "[unit][middleware][slice]")
{
    using gb::SliceDirectory;

    REQUIRE(SliceDirectory::Key(12345) == "/gb/slices/12345");
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/12345") == 12345);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/0") == 0);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/services/scene/1") == 0);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/") == 0);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/12x") == 0);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/1/2") == 0);
    REQUIRE(SliceDirectory::SliceIdFromKey("/gb/slices/18446744073709551615") ==
            18446744073709551615ull);
}

TEST_CASE("slice: 归属记录 JSON 编解码与非法值", "[unit][middleware][slice]")
{
    using gb::SliceDirectory;

    SliceRoute route;
    route.slice_id       = 987654321;
    route.scene_instance = 2;
    route.kcp_addr       = "192.168.31.124:12301";
    route.epoch          = 77;

    std::string json;
    REQUIRE(SliceDirectory::Encode(route, json));
    REQUIRE(json.find("987654321") != std::string::npos);
    REQUIRE(json.find("192.168.31.124:12301") != std::string::npos);

    SliceRoute back;
    REQUIRE(SliceDirectory::Decode(json, back));
    REQUIRE(back.slice_id == route.slice_id);
    REQUIRE(back.scene_instance == route.scene_instance);
    REQUIRE(back.kcp_addr == route.kcp_addr);
    REQUIRE(back.epoch == route.epoch);

    REQUIRE_FALSE(SliceDirectory::Decode("not json", back));
    REQUIRE_FALSE(SliceDirectory::Decode("{}", back));
    REQUIRE_FALSE(SliceDirectory::Decode(
        R"({"slice_id":1,"scene_instance":0,"kcp_addr":"","epoch":0})", back));
}

TEST_CASE("slice: 目录快照按片 ID 查归属、脏值等同删除", "[unit][middleware][slice]")
{
    using gb::SliceDirectory;

    SliceDirectory dir;
    REQUIRE(dir.Size() == 0);
    REQUIRE(dir.Lookup(1001) == nullptr);

    SliceRoute route;
    route.slice_id       = 1001;
    route.scene_instance = 1;
    route.kcp_addr       = "127.0.0.1:12300";
    route.epoch          = 5;
    std::string json;
    REQUIRE(SliceDirectory::Encode(route, json));
    dir.ApplyPut(SliceDirectory::Key(1001), json);

    REQUIRE(dir.Size() == 1);
    const auto* found = dir.Lookup(1001);
    REQUIRE(found != nullptr);
    REQUIRE(found->scene_instance == 1);
    REQUIRE(found->kcp_addr == "127.0.0.1:12300");
    REQUIRE(found->epoch == 5);
    REQUIRE(dir.Lookup(1002) == nullptr);

    // 键与值里的片 ID 不一致：拒绝写入（等同删除）
    SliceRoute mismatch = route;
    mismatch.slice_id   = 9999;
    std::string bad;
    REQUIRE(SliceDirectory::Encode(mismatch, bad));
    dir.ApplyPut(SliceDirectory::Key(1001), bad);
    REQUIRE(dir.Lookup(1001) == nullptr);

    // 非法键 / 非法 JSON 不动快照
    dir.ApplyPut(SliceDirectory::Key(1001), json);
    dir.ApplyPut("/gb/slices/abc", json);
    dir.ApplyDelete("/gb/services/scene/1");
    REQUIRE(dir.Size() == 1);
    dir.ApplyDelete(SliceDirectory::Key(1001));
    REQUIRE(dir.Size() == 0);
    dir.Clear();
    REQUIRE(dir.Size() == 0);
}

TEST_CASE("slice: 首次分配按片 ID 固定取模，已登记归属不随实例增减漂移", "[unit][middleware][slice]")
{
    using gb::SceneCandidate;
    using gb::SliceDirectory;

    const std::vector<SceneCandidate> three = {{1, "127.0.0.1:12300"},
                                               {2, "127.0.0.1:12301"},
                                               {3, "127.0.0.1:12302"}};
    REQUIRE(SliceDirectory::PickIndex(0, three) == 0);
    REQUIRE(SliceDirectory::PickIndex(7, three) == 1);
    REQUIRE(SliceDirectory::PickIndex(7, three) == 1); // 同一片恒定
    REQUIRE(SliceDirectory::PickIndex(8, three) == 2);
    REQUIRE(SliceDirectory::At(three, 1)->kcp_addr == "127.0.0.1:12301");
    REQUIRE(SliceDirectory::At(three, -1) == nullptr);
    REQUIRE(SliceDirectory::At(three, 3) == nullptr);
    REQUIRE(SliceDirectory::PickIndex(7, {}) == -1);

    // 实例从 3 台变 2 台：分配结果会变，但目录里已登记的归属不受影响
    SliceDirectory dir;
    SliceRoute route;
    route.slice_id       = 7;
    route.scene_instance = 2;
    route.kcp_addr       = "127.0.0.1:12301";
    std::string json;
    REQUIRE(SliceDirectory::Encode(route, json));
    dir.ApplyPut(SliceDirectory::Key(7), json);

    const std::vector<SceneCandidate> two = {{1, "127.0.0.1:12300"},
                                             {2, "127.0.0.1:12301"}};
    REQUIRE(SliceDirectory::PickIndex(7, two) == 1);
    REQUIRE(dir.Lookup(7)->scene_instance == 2);
    REQUIRE(dir.Lookup(7)->kcp_addr == "127.0.0.1:12301");
}
