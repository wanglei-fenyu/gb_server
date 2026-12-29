#include "gb_base_prelude.h"
import gb.base.misc;

// ============================================================================
// tests/unit/misc/singleton_test.cpp — Meyer's Singleton 唯一性与线程安全
// ============================================================================
#include "common/test_common.h"


#include <thread>
#include <type_traits>
#include <vector>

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
