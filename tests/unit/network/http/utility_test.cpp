#include <map>
#include <unordered_map>
#include <iostream>
#include <memory>
#include <cmath>
#include <iomanip>
#include <istream>
#include <sstream>
#include <openssl/evp.h>
#include <openssl/md5.h>
#include <openssl/sha.h>
#include <glaze/glaze.hpp>
#include <functional>
#include <limits>
#include <mutex>
#include <unordered_set>
#include <regex>
#include <algorithm>
#include <openssl/ssl.h>
#include <asio.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream.h>
#include <zlib.h>
#include <condition_variable>
#include <deque>
#include <type_traits>
#include <utility>
#include <string.h>
#include <climits>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <ikcp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <concurrentqueue.h>
#include <optional>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdarg>
#include <spdlog/spdlog.h>
#include <source_location>
#include <sol/sol.hpp>
#include <math.h>
#include <list>
#include <set>
#include <system_error>
#include <tuple>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <thread>
#include <vector>
#include <string>
#include <cstdlib>

import gb.net.http;
import gb.test.common;

// ============================================================================
// tests/unit/network/http/utility_test.cpp — HTTP 工具（大小写/百分号/查询串/作用域）
// ============================================================================



using namespace gb::http;

TEST_CASE("http utility: 大小写不敏感比较与哈希", "[unit][http][utility]")
{
    REQUIRE(case_insensitive_equal("Content-Type", "content-type"));
    REQUIRE(case_insensitive_equal("", ""));
    REQUIRE_FALSE(case_insensitive_equal("abc", "abcd"));
    REQUIRE_FALSE(case_insensitive_equal("abc", "abd"));

    CaseInsensitiveEqual eq;
    REQUIRE(eq("X-Trace-Id", "x-trace-id"));
    CaseInsensitiveHash h;
    REQUIRE(h("X-Trace-Id") == h("x-trace-id"));
    REQUIRE(h("") == h(""));

    CaseInsensitiveMultimap m;
    m.emplace("Content-Type", "application/json");
    m.emplace("X-Trace-Id", "abc");
    REQUIRE(m.find("content-TYPE") != m.end());
    REQUIRE(m.find("content-TYPE")->second == "application/json");
    REQUIRE(m.find("x-trace-id")->second == "abc");
    REQUIRE(m.find("missing") == m.end());
}

TEST_CASE("http utility: Percent 编解码与非法序列", "[unit][http][utility]")
{
    REQUIRE(Percent::encode("abcXYZ019-._~") == "abcXYZ019-._~");
    REQUIRE(Percent::encode("a b+c") == "a%20b%2Bc");
    REQUIRE(Percent::encode("/?&=#") == "%2F%3F%26%3D%23");
    REQUIRE(Percent::encode("") == "");

    REQUIRE(Percent::decode("a%20b%2Bc") == "a b+c");
    REQUIRE(Percent::decode("a+b") == "a b");
    REQUIRE(Percent::decode("") == "");
    REQUIRE(Percent::decode("%") == "%");        // 尾部不足两位，原样保留
    REQUIRE(Percent::decode("%2") == "%2");
    REQUIRE(Percent::decode("%GG") == std::string(1, '\0')); // 非 hex 交给 strtol，得到 0

    const std::string raw = "中文 /?&=%+#";
    REQUIRE(Percent::decode(Percent::encode(raw)) == raw);
}

TEST_CASE("http utility: QueryString create/parse 往返", "[unit][http][utility]")
{
    CaseInsensitiveMultimap fields;
    fields.emplace("a", "1");
    fields.emplace("b", "hello world");
    fields.emplace("c", "x/y+z");
    const std::string qs = QueryString::create(fields);
    REQUIRE_FALSE(qs.empty());
    const auto parsed = QueryString::parse(qs);
    REQUIRE(parsed.size() == 3);
    REQUIRE(parsed.find("A") != parsed.end());
    REQUIRE(parsed.find("A")->second == "1");
    REQUIRE(parsed.find("b")->second == "hello world");
    REQUIRE(parsed.find("C")->second == "x/y+z");

    const auto empty = QueryString::parse("");
    REQUIRE(empty.empty());
}

TEST_CASE("http utility: ScopeRunner 停止后拒绝新锁并等待在途锁", "[unit][http][utility]")
{
    ScopeRunner runner;
    auto lock = runner.continue_lock();
    REQUIRE(lock != nullptr);

    std::atomic<bool> stopped{false};
    std::thread t([&] { runner.stop(); stopped.store(true); });
    REQUIRE_FALSE(testutil::WaitUntil([&] { return stopped.load(); }, 50)); // 在途锁未释放应阻塞
    REQUIRE_FALSE(stopped.load());
    lock.reset();
    t.join();
    REQUIRE(stopped.load());

    REQUIRE(runner.continue_lock() == nullptr); // stop 后拒绝新锁
    runner.stop();                              // 幂等
}
