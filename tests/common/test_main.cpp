#define CATCH_CONFIG_RUNNER

// Catch2 必须先包含以识别 CATCH_CONFIG_RUNNER
#include <cstddef>
#include <source_location>
#include <string_view>
#include <utility>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <format>
#include <stdexcept>
#include <functional>
#include <type_traits>
#include <catch2/catch_all.hpp>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif

import gb.base.log;
import gb.base.log.net;
import gb.test.lua;

namespace
{
/// 是否显式给了测试筛选表达式（tag / 用例名通配）或仅是查看类选项。
bool HasExplicitTestSpec(int argc, char* argv[])
{
    for (int i = 1; i < argc; i++)
    {
        const std::string a = argv[i];
        if (!a.empty() && a.front() == '[')
            return true;
        if (a.rfind("--list", 0) == 0 || a == "--help" || a == "-?")
            return true;
    }
    return false;
}

/// "全部"模式：按套件分进程依次运行。
///
/// 各套件对全局状态的假设互斥：Lua 套件会 InitMainWorker() 设置
/// thread_local current worker，而 [unit] 里的 [noworker] 用例要求它为空；
/// 旧 test/unit_test 用 headless 子进程 + 正常模式两套进程规避了这一点。
/// 合并成单一可执行文件后，用分进程保持同样的隔离，与 run_tests.py all 一致。
int RunSuitesInSeparateProcesses(int argc, char* argv[])
{
    static const char* kSuites[] = {
        "[unit]", "[lua-unit]", "[lua-integration]", "[microbench]", "[macrobench]"};

    std::string self = argv[0] ? argv[0] : "gb_tests";
#ifdef _WIN32
    // cmd.exe 对带正斜杠的可执行路径更挑剔，统一成本地反斜杠
    for (char& c : self)
        if (c == '/')
            c = '\\';
#endif
#ifndef _WIN32
    std::string extra;
    for (int i = 1; i < argc; i++)
        extra += " \"" + std::string(argv[i]) + "\"";
#endif

    int failed = 0;
    for (const char* suite : kSuites)
    {
        int rc = 0;
#ifdef _WIN32
        // 不经过 cmd.exe：cmd 会剥离 "path" "tag" 的首层引号，把整串误判成命令名
        std::vector<char*> av;
        av.push_back(self.data());
        av.push_back(const_cast<char*>(suite));
        for (int i = 1; i < argc; i++)
            av.push_back(argv[i]);
        av.push_back(nullptr);
        rc = static_cast<int>(_spawnv(_P_WAIT, self.c_str(), av.data()));
#else
        const std::string cmd = "\"" + self + "\" \"" + suite + "\"" + extra;
        rc = std::system(cmd.c_str());
#endif
        if (rc != 0)
            failed++;
    }
    return failed == 0 ? 0 : 1;
}
} // namespace

/// gb_tests — 单元测试 / Lua 测试 / 微基准 / 宏基准确认入口。
///
/// 默认不启动 App / Lua / 中间件，进程内自包含；
/// 仅当运行 [lua] 相关用例时才懒初始化 main worker 与 Lua 绑定。
/// 日志默认静音（负向用例会故意触发大量错误日志），可通过
/// 环境变量 GB_TEST_LOG_LEVEL=trace|debug|info|warn|err 打开。
int main(int argc, char* argv[])
{
    auto logger = spdlog::stdout_color_mt(gb::log::kLoggerName);

    spdlog::level::level_enum level = spdlog::level::off;
    if (const char* env = std::getenv("GB_TEST_LOG_LEVEL"))
    {
        if (std::strcmp(env, "trace") == 0)
            level = spdlog::level::trace;
        else if (std::strcmp(env, "debug") == 0)
            level = spdlog::level::debug;
        else if (std::strcmp(env, "info") == 0)
            level = spdlog::level::info;
        else if (std::strcmp(env, "warn") == 0)
            level = spdlog::level::warn;
        else if (std::strcmp(env, "err") == 0 || std::strcmp(env, "error") == 0)
            level = spdlog::level::err;
        else if (std::strcmp(env, "critical") == 0)
            level = spdlog::level::critical;
    }
    logger->set_level(level);
    spdlog::set_default_logger(logger);

    // 网络层日志默认直接写 stderr，测试时静默以避免污染输出
    netlog::SetLogSink([](netlog::Level, const char*, size_t) {});

    // 无显式筛选时按套件分进程跑，避免套件间全局状态互相污染
    if (!HasExplicitTestSpec(argc, argv))
        return RunSuitesInSeparateProcesses(argc, argv);

    int result = Catch::Session().run(argc, argv);

    // 若运行过 Lua 测试：在 Lua state 仍存活时清理中间件连接，
    // 避免静态析构阶段 thread_local sol::main_function 析构到已销毁的 Lua state。
    luatest::ShutdownEnv();

    return result;
}
