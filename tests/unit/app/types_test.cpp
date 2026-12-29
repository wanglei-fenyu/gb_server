#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <set>
#include <vector>
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <climits>
#include <iostream>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <condition_variable>
#include <optional>
#include <unordered_map>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <spdlog/spdlog.h>
#include <source_location>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

import gb.contracts;
import gb.test.common;

// ============================================================================
// tests/unit/app/types_test.cpp — APP_TYPE 枚举与名称表契约
// ============================================================================


TEST_CASE("app types: APP_TYPE 连续且与端口分块槽位一致", "[unit][app]")
{
    REQUIRE(APP_None == 0);
    REQUIRE(APP_DB == 1);
    REQUIRE(APP_GAME == 2);
    REQUIRE(APP_SCENE == 3);
    REQUIRE(APP_GATEWAY == 4);
    REQUIRE(APP_LOGIN == 5);
    REQUIRE(APP_MAIL == 6);
    REQUIRE(APP_CHAT == 7);
    REQUIRE(APP_MAX == APP_CHAT);
    REQUIRE(static_cast<int>(APP_MAX) == 7);
}

TEST_CASE("app types: IsValidAppType 仅接受 1..APP_MAX", "[unit][app]")
{
    REQUIRE_FALSE(AppTypeMgr::IsValidAppType(APP_None));
    REQUIRE_FALSE(AppTypeMgr::IsValidAppType(-1));
    REQUIRE_FALSE(AppTypeMgr::IsValidAppType(APP_MAX + 1));
    REQUIRE_FALSE(AppTypeMgr::IsValidAppType(1000));
    for (int v = APP_DB; v <= APP_MAX; ++v)
        REQUIRE(AppTypeMgr::IsValidAppType(v));
}

TEST_CASE("app types: GetAppName 全类型覆盖且未知返回空串", "[unit][app]")
{
    auto* mgr = AppTypeMgr::Instance();
    REQUIRE(mgr == AppTypeMgr::Instance());
    REQUIRE(mgr->GetAppName(APP_DB) == "db");
    REQUIRE(mgr->GetAppName(APP_GAME) == "game");
    REQUIRE(mgr->GetAppName(APP_SCENE) == "scene");
    REQUIRE(mgr->GetAppName(APP_GATEWAY) == "gateway");
    REQUIRE(mgr->GetAppName(APP_LOGIN) == "login");
    REQUIRE(mgr->GetAppName(APP_MAIL) == "mail");
    REQUIRE(mgr->GetAppName(APP_CHAT) == "chat");
    REQUIRE(mgr->GetAppName(APP_None).empty());
    REQUIRE(mgr->GetAppName(static_cast<APP_TYPE>(99)).empty());
}
