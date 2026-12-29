#include "gb_base_prelude.h"
import gb.runtime.network;

// ============================================================================
// tests/unit/network/rpc/rpc_function_help_test.cpp — 函数特征与载荷提取
// ============================================================================
#include "common/test_common.h"


#include <tuple>
#include <type_traits>

namespace
{
int FreeFn(int, double) { return 0; }
struct Functor
{
    void operator()(std::string, int) const {}
};
}

TEST_CASE("rpc_function_help: function_traits 提取退化参数", "[unit][rpc][traits]")
{
    using A = gb::function_traits<decltype(&FreeFn)>::args_tuple;
    static_assert(std::is_same_v<A, std::tuple<int, double>>);
    REQUIRE(gb::function_traits<decltype(&FreeFn)>::arity == 2);

    using B = gb::function_traits<Functor>::args_tuple;
    static_assert(std::is_same_v<B, std::tuple<std::string, int>>);
    REQUIRE(gb::function_traits<Functor>::arity == 2);

    auto lambda = [](const int& x, char*) {};
    using C = gb::function_traits<decltype(lambda)>::args_tuple;
    static_assert(std::is_same_v<C, std::tuple<int, char*>>);
    REQUIRE(gb::function_traits<decltype(lambda)>::arity == 2);
}

TEST_CASE("rpc_function_help: tuple_tail_t 跳过前 N 个元素", "[unit][rpc][traits]")
{
    using T = std::tuple<int, double, std::string, char>;
    static_assert(std::is_same_v<gb::tuple_tail_t<0, T>, T>);
    static_assert(std::is_same_v<gb::tuple_tail_t<1, T>, std::tuple<double, std::string, char>>);
    static_assert(std::is_same_v<gb::tuple_tail_t<2, T>, std::tuple<std::string, char>>);
    static_assert(std::is_same_v<gb::tuple_tail_t<4, T>, std::tuple<>>);
    REQUIRE(std::tuple_size_v<gb::tuple_tail_t<3, T>> == 1);
}

TEST_CASE("rpc_function_help: GetMsgData 未压缩按 meta_size/data_size 切片", "[unit][rpc][traits]")
{
    gb::Meta meta{};
    meta.compress_type = CompressTypeNone;

    auto rb = std::make_shared<gb::ReadBuffer>();
    gb::WriteBuffer wb;
    const std::string frame = "META" + std::string("payload-bytes") + "TRAIL";
    wb.Append(frame.data(), static_cast<int>(frame.size()));
    wb.SwapOut(rb.get());

    std::string out;
    gb::GetMsgData(meta, rb, 4, 13, out);
    REQUIRE(out == "payload-bytes");

    gb::GetMsgData(meta, rb, 0, 4, out);
    REQUIRE(out == "META");
    gb::GetMsgData(meta, rb, 0, 0, out);
    REQUIRE(out.empty());
}
