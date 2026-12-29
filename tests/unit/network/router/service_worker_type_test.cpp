#include <map>
#include <string>
#include <utility>
#include <set>
#include <vector>
#include <functional>
#include <memory>
#include <cstddef>
#include <concurrentqueue.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <future>
#include <unordered_map>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <asio.hpp>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <lua.hpp>
#include <sol/sol.hpp>
#include <climits>
#include <iostream>
#include <initializer_list>
#include <memory_resource>
#include <queue>
#include <spdlog/spdlog.h>
#include <source_location>
#include <string.h>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <deque>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <cstdlib>
#include <math.h>
#include <list>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <type_traits>

import gb.contracts;
import gb.runtime.worker;
import gb.test.common;

// ============================================================================
// tests/unit/network/router/service_worker_type_test.cpp — 枚举与消息编号分段契约
// ============================================================================



TEST_CASE("router enums: ServiceWorkerType 连续且为 uint8_t", "[unit][router][enum]")
{
    static_assert(std::is_same_v<std::underlying_type_t<gb::ServiceWorkerType>, uint8_t>);
    REQUIRE(gb::SWT_Normal == 0);
    REQUIRE(gb::SWT_AI == 1);
    REQUIRE(gb::SWT_Navigation == 2);
    REQUIRE(gb::SWT_Count == 3);
}

TEST_CASE("router enums: MessageType 段位起点与 stride 一致", "[unit][router][enum]")
{
    static_assert(std::is_same_v<std::underlying_type_t<gb::MessageType>, uint32_t>);
    REQUIRE(gb::MT_Begin == 0);
    REQUIRE(gb::MT_EchoBench / 10000 == 0); // 段位 0，进程内
    REQUIRE(gb::MT_Http % 10000 == 0);
    REQUIRE(gb::MT_Segment_Game_Begin == 40000);
    REQUIRE(gb::MT_Segment_Scene_Begin == 50000);
    REQUIRE(gb::MT_Segment_Mail_Begin == 60000);
    REQUIRE(gb::MT_Segment_Chat_Begin == 70000);
    REQUIRE(gb::MT_Game_ClientMsg == 40001);
    REQUIRE(gb::MT_Scene_ClientMsg == 50001);
    REQUIRE(gb::MT_Mail_Send == 60001);
    REQUIRE(gb::MT_Chat_Message == 70001);
    REQUIRE(gb::MT_End > gb::MT_Chat_Message);
    for (uint32_t t : {gb::MT_Heartbeat_Ping, gb::MT_Heartbeat_Pong,
                       gb::MT_Auth_Register, gb::MT_Auth_Login,
                       gb::MT_Player_Load, gb::MT_Route_Pick,
                       gb::MT_Game_PlayerOffline, gb::MT_Scene_PlayerOffline})
        REQUIRE(t < 10000); // 进程内段不参与 gate 转发
}
