#pragma once
// ============================================================================
// tests/lua/lua_runner.h — Lua 脚本测试驱动
//
// 负责：
//   1. 懒初始化测试用 Lua 环境（WorkerManager::InitMainWorker + 全部 _lua_ 绑定）；
//   2. 注入 _gb_test_now_ms（单调毫秒时钟）给 Lua 框架；
//   3. 加载 tests/lua/framework.lua 与单个测试脚本，逐个驱动用例协程
//      （期间持续 pump Worker::ProcessFrame，使 timer / Redis / PG / NATS / ETCD
//       回调得以执行），处理超时与错误捕获；
//   4. 进程退出前清理中间件连接，避免静态析构顺序问题。
// ============================================================================

#include <string>
#include <vector>

namespace luatest
{

struct CaseResult
{
    std::string name;
    bool        ok = false;
    std::string message;
};

struct FileResult
{
    std::string            path;
    std::string            load_error;
    std::vector<CaseResult> cases;
    int                    passed = 0;
    int                    failed = 0;
};

/// 懒初始化 Lua 测试环境；成功返回 true。
bool EnsureEnv();

/// 环境是否已经初始化。
bool EnvInitialized();

/// 运行一个 Lua 测试脚本文件（framework.lua 会被重新加载，重置用例表）。
FileResult RunFile(const std::string& path, int default_timeout_ms = 10000);

/// 发现并运行目录下所有 *.lua（按文件名排序）。
std::vector<FileResult> RunDirectory(const std::string& dir, int default_timeout_ms = 10000);

/// 进程退出前清理中间件连接（仅在已初始化时生效）。
void ShutdownEnv();

} // namespace luatest
