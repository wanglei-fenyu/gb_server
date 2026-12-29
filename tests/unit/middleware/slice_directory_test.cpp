#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <utility>
#include <memory>
#include <atomic>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <async_simple/Future.h>
#include <async_simple/Promise.h>
#include <async_simple/coro/Lazy.h>
#include <mutex>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>
#include <spdlog/spdlog.h>
#include <source_location>
#include <climits>
#include <map>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <deque>
#include <ikcp.h>
#include <algorithm>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <type_traits>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <vector>

import gb.middleware.redis;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/slice_directory_test.cpp — 片 ID 与归属记录纯逻辑
// ============================================================================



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

TEST_CASE("slice: hash field 与片 ID 互转", "[unit][middleware][slice]")
{
    using gb::SliceDirectory;

    REQUIRE(SliceDirectory::HashKey("win_dev") == "win_dev:slices");
    REQUIRE(SliceDirectory::HashKey("linux_dev") == "linux_dev:slices");
    REQUIRE(SliceDirectory::Field(12345) == "12345");
    REQUIRE(SliceDirectory::SliceIdFromField("12345") == 12345);
    REQUIRE(SliceDirectory::SliceIdFromField("0") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("/gb/slices/1") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("12x") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("1/2") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("-1") == 0);
    REQUIRE(SliceDirectory::SliceIdFromField("18446744073709551615") ==
            18446744073709551615ull);
    REQUIRE(SliceDirectory::SliceIdFromField("18446744073709551616") == 0);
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

TEST_CASE("slice: 首次分配按片 ID 固定取模", "[unit][middleware][slice]")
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
}
