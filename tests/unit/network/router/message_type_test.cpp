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
// tests/unit/network/router/message_type_test.cpp — 消息号枚举常量
// ============================================================================


TEST_CASE("router enums: 进场景协议编号落在 game 段", "[unit][router][enum]")
{
    REQUIRE(gb::MT_Game_EnterScene == 40003);
    REQUIRE(gb::MT_Game_EnterSceneResp == 40004);
    REQUIRE(gb::MT_Game_EnterScene / 10000 == 4);
    REQUIRE(gb::MT_Game_EnterSceneResp / 10000 == 4);
    REQUIRE(gb::MT_Game_PlayerDataGet == 40005);
    REQUIRE(gb::MT_Game_PlayerDataGetResp == 40006);
    REQUIRE(gb::MT_Game_PlayerDataSet == 40007);
    REQUIRE(gb::MT_Game_PlayerDataSetResp == 40008);
}
