#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <asio.hpp>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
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
#include <utility>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <thread>
#include <type_traits>
#include <vector>

import gb.base.misc;
import gb.test.common;

// ============================================================================
// tests/unit/misc/singleton_test.cpp — Meyer's Singleton 唯一性与线程安全
// ============================================================================



namespace
{
struct Probe : Singleton<Probe>
{
    int value{42};
};

struct Other : Singleton<Other>
{
    int value{7};
};
}

TEST_CASE("singleton: 同一类型实例唯一且不同类型互不影响", "[unit][singleton]")
{
    auto* a = Probe::Instance();
    auto* b = Probe::Instance();
    REQUIRE(a == b);
    REQUIRE(a->value == 42);

    a->value = 123;
    REQUIRE(b->value == 123);

    REQUIRE(static_cast<void*>(Other::Instance()) != static_cast<void*>(a));
    REQUIRE(Other::Instance()->value == 7);

    static_assert(!std::is_copy_constructible_v<Probe>);
    static_assert(!std::is_copy_assignable_v<Probe>);
}

TEST_CASE("singleton: 多线程首次访问也得到同一实例", "[unit][singleton]")
{
    constexpr int kThreads = 8;
    std::vector<Probe*> got(kThreads, nullptr);
    std::vector<std::thread> ts;
    for (int i = 0; i < kThreads; ++i)
        ts.emplace_back([&, i] { got[i] = Probe::Instance(); });
    for (auto& t : ts) t.join();
    for (auto* p : got) REQUIRE(p == got[0]);
}
