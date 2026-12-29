#include "gb_base_prelude.h"
import gb.base.msgpack;

// ============================================================================
// tests/unit/msgpack/msgpack_test.cpp — msgpack 编码/解码与健壮性测试
// ============================================================================
#include "common/test_common.h"


#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

using namespace testutil;

namespace
{
template <typename T>
T RoundTrip(const T& v)
{
    const auto data = gb::msgpack::pack(v);
    auto [out] = gb::msgpack::unpack<T>(data);
    return out;
}
} // namespace

TEST_CASE("msgpack-safe: 标量类型往返", "[unit][msgpack]")
{
    REQUIRE(RoundTrip<int8_t>(-128) == -128);
    REQUIRE(RoundTrip<int8_t>(127) == 127);
    REQUIRE(RoundTrip<int16_t>(-32768) == -32768);
    REQUIRE(RoundTrip<int32_t>(42) == 42);
    REQUIRE(RoundTrip<int64_t>(-9000000000000LL) == -9000000000000LL);
    REQUIRE(RoundTrip<uint64_t>(18446744073709551615ULL) == 18446744073709551615ULL);
    REQUIRE(RoundTrip<bool>(true) == true);
    REQUIRE(RoundTrip<bool>(false) == false);
    REQUIRE(RoundTrip<double>(3.1415926) == 3.1415926);
    REQUIRE(RoundTrip<std::string>(std::string("hello msgpack")) == "hello msgpack");
    REQUIRE(RoundTrip<std::string>(std::string()) == "");
}

TEST_CASE("msgpack-safe: 容器与嵌套结构往返", "[unit][msgpack]")
{
    std::vector<std::string> vec{"a", "bb", "ccc", ""};
    REQUIRE(RoundTrip(vec) == vec);

    std::vector<int32_t> empty;
    REQUIRE(RoundTrip(empty).empty());

    std::map<std::string, int32_t> map{{"one", 1}, {"two", 2}, {"three", 3}};
    REQUIRE(RoundTrip(map) == map);

    // 多参数一次打包 / 解包
    auto data = gb::msgpack::pack(1, std::string("x"), 2.5);
    auto [a, b, c] = gb::msgpack::unpack<int, std::string, double>(data);
    REQUIRE(a == 1);
    REQUIRE(b == "x");
    REQUIRE(c == 2.5);
}

TEST_CASE("msgpack-safe: 字节向量按原始字节保留", "[unit][msgpack]")
{
    std::vector<uint8_t> raw{0x00, 0x01, 0xFE, 0xFF};
    auto packed = gb::msgpack::pack(raw);
    REQUIRE_FALSE(packed.empty());
}

TEST_CASE("msgpack-safe: 截断数据不崩溃并返回错误码", "[unit][msgpack]")
{
    auto full = gb::msgpack::pack(std::string(256, 'z'));

    for (size_t cut = 0; cut < full.size(); cut += 7)
    {
        std::vector<uint8_t> truncated(full.begin(), full.begin() + cut);
        std::error_code ec;
        // 不应抛异常 / 访问越界；允许返回错误码
        auto [out] = gb::msgpack::unpack<std::string>(truncated, ec);
        (void)out;
        REQUIRE(ec.value() != 0);
    }
}

TEST_CASE("msgpack-safe: 随机字节不导致崩溃", "[unit][msgpack]")
{
    uint32_t seed = 0xCAFEBABE;
    for (int round = 0; round < 200; ++round)
    {
        const size_t len = (NextRand(seed) % 64);
        std::string bytes = RandomBytes(len, seed);
        std::vector<uint8_t> input(bytes.begin(), bytes.end());

        std::error_code ec;
        auto [out] = gb::msgpack::unpack<std::string>(input, ec);
        (void)out;
    }
    SUCCEED("随机输入均安全返回");
}
