// ============================================================================
// gb.test.lua — Lua 脚本测试驱动模块（S9 由 tests/lua/lua_runner.h 转为模块）
// 实现单元：tests/lua/lua_runner.cpp
// ============================================================================
module;
#include <string>
#include <vector>

export module gb.test.lua;

export {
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

/// 清掉 Lua 测试环境对进程全局状态的污染，供每个套件结束后调用。
void ResetTestGlobals();

/// 运行一个 Lua 测试脚本文件（framework.lua 会被重新加载，重置用例表）。
FileResult RunFile(const std::string& path, int default_timeout_ms = 10000);

/// 发现并运行目录下所有 *.lua（按文件名排序）。
std::vector<FileResult> RunDirectory(const std::string& dir, int default_timeout_ms = 10000);

/// 进程退出前清理中间件连接（仅在已初始化时生效）。
void ShutdownEnv();

} // namespace luatest
}
