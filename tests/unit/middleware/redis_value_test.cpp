#include <asio.hpp>
#include <asio/steady_timer.hpp>
#include <hiredis/hiredis.h>
#include <hiredis/async.h>
#include <cstdint>
#include <utility>
#include <atomic>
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
#include <cmath>
#include <memory>
#include <string>
#include <vector>

import gb.middleware.redis;
import gb.test.common;

// ============================================================================
// tests/unit/middleware/redis_value_test.cpp — RedisValue 工厂 / 转换 / RESP 回复适配测试
// ============================================================================



using namespace testutil;

TEST_CASE("redis_value: 工厂与类型判定", "[unit][redis]")
{
    REQUIRE(RedisValue::MakeNil().is_nil());
    REQUIRE_FALSE(RedisValue::MakeNil().has_value());

    auto b = RedisValue::MakeBool(true);
    REQUIRE(b.is_bool());
    REQUIRE(b.has_value());
    REQUIRE(b.bool_val);

    auto i = RedisValue::MakeInt(-42);
    REQUIRE(i.is_int());
    REQUIRE(i.int_val == -42);

    auto d = RedisValue::MakeDouble(3.5);
    REQUIRE(d.is_double());
    REQUIRE(d.dbl_val == 3.5);

    auto s = RedisValue::MakeStr("hello");
    REQUIRE(s.is_str());
    REQUIRE(s.str_val == "hello");

    auto arr = RedisValue::MakeArray(std::make_shared<std::vector<RedisValue>>());
    REQUIRE(arr.is_array());
    REQUIRE(arr.array_val != nullptr);

    auto err = RedisValue::MakeError("ERR bad");
    REQUIRE(err.is_error());
    REQUIRE_FALSE(err.has_value());
    REQUIRE_FALSE(err.err().ok());
    REQUIRE(err.err().message == "ERR bad");
    REQUIRE(RedisValue::MakeInt(1).err().ok());
}

TEST_CASE("redis_value: as_* 类型转换与容错", "[unit][redis]")
{
    REQUIRE(RedisValue::MakeStr("abc").as_str() == "abc");
    REQUIRE(RedisValue::MakeInt(123).as_str() == "123");
    REQUIRE(RedisValue::MakeBool(true).as_str() == "1");
    REQUIRE(RedisValue::MakeDouble(2.0).as_str() == std::to_string(2.0));

    REQUIRE(RedisValue::MakeStr("77").as_int() == 77);
    REQUIRE(RedisValue::MakeStr("-5").as_int() == -5);
    REQUIRE(RedisValue::MakeStr("not-a-number").as_int() == 0); // 容错，不抛异常
    REQUIRE(RedisValue::MakeDouble(9.9).as_int() == 9);
    REQUIRE(RedisValue::MakeInt(0).as_bool() == false);
    REQUIRE(RedisValue::MakeInt(5).as_bool() == true);
    REQUIRE(RedisValue::MakeStr("true").as_bool() == true);
    REQUIRE(RedisValue::MakeStr("1").as_bool() == true);
    REQUIRE(RedisValue::MakeStr("0").as_bool() == false);

    REQUIRE(RedisValue::MakeStr("2.5").as_double() == Catch::Approx(2.5));
    REQUIRE(RedisValue::MakeStr("bad").as_double() == 0.0);
    REQUIRE(RedisValue::MakeInt(4).as_double() == 4.0);

    // 类型不匹配时返回默认值
    REQUIRE(RedisValue::MakeNil().as_str().empty());
    REQUIRE(RedisValue::MakeNil().as_int() == 0);
    REQUIRE(RedisValue::MakeNil().as_bool() == false);
}

TEST_CASE("redis_value: 数组与键值对转换", "[unit][redis]")
{
    auto arr = std::make_shared<std::vector<RedisValue>>();
    arr->push_back(RedisValue::MakeStr("a"));
    arr->push_back(RedisValue::MakeStr("1.5"));
    arr->push_back(RedisValue::MakeStr("b"));
    arr->push_back(RedisValue::MakeStr("2"));
    arr->push_back(RedisValue::MakeInt(3));

    auto v = RedisValue::MakeArray(arr);
    auto strs = v.as_str_array();
    REQUIRE(strs == std::vector<std::string>{"a", "1.5", "b", "2", "3"});

    auto pairs = v.as_pairs();
    REQUIRE(pairs.size() == 2);
    REQUIRE(pairs[0].first == "a");
    REQUIRE(pairs[0].second == Catch::Approx(1.5));
    REQUIRE(pairs[1].first == "b");
    REQUIRE(pairs[1].second == Catch::Approx(2.0));

    // 奇数长度时忽略最后未配对元素
    auto odd = std::make_shared<std::vector<RedisValue>>();
    odd->push_back(RedisValue::MakeStr("k"));
    REQUIRE(RedisValue::MakeArray(odd).as_pairs().empty());

    // 非数组类型安全返回空
    REQUIRE(RedisValue::MakeStr("x").as_str_array().empty());
    REQUIRE(RedisValue::MakeInt(1).as_pairs().empty());
}

TEST_CASE("redis_value: FromReply 适配 hiredis 回复树", "[unit][redis]")
{
    SECTION("空指针")
    {
        auto v = RedisValue::FromReply(nullptr);
        REQUIRE(v.is_error());
    }

    SECTION("NIL / INTEGER / DOUBLE / BOOL / STATUS / ERROR")
    {
        redisReply r{};
        r.type = REDIS_REPLY_NIL;
        REQUIRE(RedisValue::FromReply(&r).is_nil());

        r.type = REDIS_REPLY_INTEGER;
        r.integer = 1234567890123LL;
        auto iv = RedisValue::FromReply(&r);
        REQUIRE(iv.is_int());
        REQUIRE(iv.as_int() == 1234567890123LL);

        r.type = REDIS_REPLY_DOUBLE;
        r.dval = 1.25;
        REQUIRE(RedisValue::FromReply(&r).as_double() == Catch::Approx(1.25));

        r.type = REDIS_REPLY_BOOL;
        r.integer = 1;
        REQUIRE(RedisValue::FromReply(&r).as_bool() == true);

        r.type = REDIS_REPLY_STATUS;
        r.str = const_cast<char*>("OK");
        r.len = 2;
        REQUIRE(RedisValue::FromReply(&r).as_str() == "OK");

        r.type = REDIS_REPLY_ERROR;
        r.str = const_cast<char*>("WRONGTYPE");
        r.len = 9;
        auto ev = RedisValue::FromReply(&r);
        REQUIRE(ev.is_error());
        REQUIRE(ev.error_msg == "WRONGTYPE");
    }

    SECTION("ARRAY 递归解析")
    {
        redisReply elem1{};
        elem1.type = REDIS_REPLY_STRING;
        elem1.str = const_cast<char*>("foo");
        elem1.len = 3;

        redisReply elem2{};
        elem2.type = REDIS_REPLY_INTEGER;
        elem2.integer = 7;

        redisReply* elems[2] = {&elem1, &elem2};
        redisReply root{};
        root.type = REDIS_REPLY_ARRAY;
        root.elements = 2;
        root.element = elems;

        auto v = RedisValue::FromReply(&root);
        REQUIRE(v.is_array());
        REQUIRE(v.array_val->size() == 2);
        REQUIRE((*v.array_val)[0].as_str() == "foo");
        REQUIRE((*v.array_val)[1].as_int() == 7);
    }

    SECTION("空数组与 MAP")
    {
        redisReply empty{};
        empty.type = REDIS_REPLY_ARRAY;
        empty.elements = 0;
        empty.element = nullptr;
        auto ev = RedisValue::FromReply(&empty);
        REQUIRE(ev.is_array());
        REQUIRE(ev.array_val->empty());

        redisReply k{};
        k.type = REDIS_REPLY_STRING;
        k.str = const_cast<char*>("field");
        k.len = 5;
        redisReply val{};
        val.type = REDIS_REPLY_STRING;
        val.str = const_cast<char*>("value");
        val.len = 5;
        redisReply* m[2] = {&k, &val};
        redisReply map{};
        map.type = REDIS_REPLY_MAP;
        map.elements = 2;
        map.element = m;
        auto mv = RedisValue::FromReply(&map);
        REQUIRE(mv.is_map());
        REQUIRE(mv.map_val->size() == 1);
        REQUIRE(mv.map_val->at(0).first == "field");
        REQUIRE(mv.map_val->at(0).second.as_str() == "value");
    }
}
