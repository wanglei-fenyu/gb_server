// ============================================================================
// tests/lua/lua_test_cases.cpp — Lua 测试的 Catch2 入口
//
// 把 tests/lua/unit/*.lua 和 tests/lua/integration/*.lua 注册为两个 Catch2 套件：
//   [lua-unit]        不依赖外部服务（msgpack / Meta / proto / timer / log 等）
//   [lua-integration] 依赖外部服务（Redis / PostgreSQL / NATS / ETCD）
//
// 每个 Lua 文件的每个用例都会单独打印 [PASS]/[FAIL] 及失败详情。
// ============================================================================
#include <catch2/catch_test_macros.hpp>

#ifdef CHECK
#undef CHECK
#endif

#include "lua/lua_runner.h"

#include <cstdio>
#include <filesystem>
#include <string>

namespace
{

namespace fs = std::filesystem;

int RunAndReport(const char* label, const char* subdir, int default_timeout_ms)
{
    fs::path dir = fs::path(__FILE__).parent_path() / subdir;

    auto results = luatest::RunDirectory(dir.string(), default_timeout_ms);

    int total_cases  = 0;
    int failed_cases = 0;
    int load_errors  = 0;

    for (auto& r : results)
    {
        if (!r.load_error.empty())
        {
            std::printf("[FAIL] %s :: load error: %s\n", r.path.c_str(), r.load_error.c_str());
            ++load_errors;
            continue;
        }

        std::printf("-- %s (%zu case(s))\n", r.path.c_str(), r.cases.size());
        for (auto& c : r.cases)
        {
            ++total_cases;
            if (c.ok)
            {
                std::printf("  [PASS] %s\n", c.name.c_str());
            }
            else
            {
                ++failed_cases;
                std::printf("  [FAIL] %s\n         %s\n", c.name.c_str(), c.message.c_str());
            }
        }
    }

    std::fflush(stdout);
    std::printf("[lua] %s: %zu file(s), %d case(s), %d failure(s), %d load error(s)\n",
                label, results.size(), total_cases, failed_cases, load_errors);
    std::fflush(stdout);

    if (results.empty() || total_cases == 0)
    {
        std::printf("[lua] %s: no test scripts found under %s\n", label, dir.string().c_str());
        std::fflush(stdout);
        return 1;
    }
    return (failed_cases > 0 || load_errors > 0) ? 1 : 0;
}

} // namespace

TEST_CASE("Lua unit tests", "[lua][lua-unit]")
{
    const int rc = RunAndReport("unit", "unit", 8000);
    luatest::ResetTestGlobals();
    REQUIRE(rc == 0);
}

TEST_CASE("Lua integration tests", "[lua][lua-integration]")
{
    const int rc = RunAndReport("integration", "integration", 25000);
    luatest::ResetTestGlobals();
    REQUIRE(rc == 0);
}
