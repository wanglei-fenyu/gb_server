// ============================================================================
// gb.runtime.worker : lua_reload — Lua 热重载（gb::lua_reload）
//   实现单元：lua_reload.cpp（module gb.runtime.worker;）
// ============================================================================
module;
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

export module gb.runtime.worker : lua_reload;
export {
// Lua 热重载：源文件直改 + 内容指纹 + 预检编译 + 逐 Worker 帧边界切换 + 回滚。
//
// 触发方式：
//   - debug：watcher 轮询 script/ 目录（去抖后自动 Reload）
//   - release：关闭 watch，仅通过 admin GM 命令 POST /admin/lua/reload | rollback 触发
//
// 约定：
//   - 线上脚本仍直接修改原 script/ 目录（无版本目录/无 manifest）；
//   - 每次加载成功后在内存保留 last-good 快照，rollback 可切回上一份成功版本；
//   - 新版本失败（预检或入口脚本执行出错）时不切换任何 Worker，旧版本继续服务。

namespace gb::lua_reload
{

struct Config
{
    bool        watch          = false;
    int         watch_interval_ms = 500;
    int         debounce_ms    = 400;
    bool        debug          = false; ///< 开放完整标准库 + LuaPanda 调试器（仅开发）
    std::string script_root;            ///< 脚本根目录（解析后的绝对/相对路径）
    std::string entry = "main.lua";     ///< 普通 Worker 业务入口（相对 script_root，/ 分隔）
    /// 主线程（Main Worker）入口，缺省所有服务共用 common/main_worker.lua；
    /// 可由 config.yml 的 lua.main_entry 外部指定，随时切换（留空回到缺省）。
    std::string main_entry = "common/main_worker.lua";
};

/// 进程级 Lua 配置（懒加载自 config.yml 的 lua.*；缺省按构建模式）。
const Config& GetConfig();

/// 按 Worker 类型解析入口脚本相对路径（/ 分隔）：
///   - 主线程（Main Worker）：cfg.main_entry，空时回退 common/main_worker.lua；
///   - 普通 Worker：cfg.entry。
std::string ResolveWorkerEntry(const Config& cfg, bool is_main_worker);

/// 设置当前服务名（db/game/login/gateway），用于缺省推导入口 server/<name>/main.lua。
/// 必须在首次 GetConfig() 之前调用（ServerApp 构造期间）；配置已加载后调用不生效。
void SetServiceName(const std::string& name);

/// 测试用：覆盖配置（不触发 watcher）。
void OverrideConfigForTest(const Config& cfg);

struct Snapshot
{
    std::string                        fingerprint; ///< 全量内容 sha256
    std::map<std::string, std::string> files;      ///< 相对路径（/ 分隔）-> 内容

    /// 日志/指标中展示的短版本：src#xxxxxxxx
    std::string ShortVersion() const;
};

using SnapshotPtr = std::shared_ptr<const Snapshot>;

/// 递归扫描脚本根目录下全部 .lua，生成内容指纹快照。失败返回 false 并写 err。
bool ScanScripts(const std::string& root, Snapshot& out, std::string& err);

/// 在临时 Lua 状态中把快照内全部 .lua 编译一遍（不执行），检查语法/字节码。
bool CompileSnapshot(const Snapshot& snap, std::string& err);

struct WorkerOutcome
{
    uint32_t    worker = 0;
    bool        ok     = false;
    std::string error;
};

struct ReloadResult
{
    bool                       ok     = false;
    bool                       dry_run = false;
    std::string                from;
    std::string                to;
    std::string                error;
    std::vector<WorkerOutcome> workers;
};

struct Status
{
    std::string current;
    std::string last_good;
    bool        watch = false;
    std::string last_action;
    std::string last_result;
    std::string last_time;
};

class LuaReloadManager
{
public:
    static LuaReloadManager& Instance();

    /// 启动 watcher 线程（仅 watch=true 时生效；幂等）。
    void StartWatcher();
    /// 停止 watcher 线程（幂等）。
    void StopWatcher();

    /// 重新加载当前 script/ 目录内容到所有（或指定）Worker。
    /// dry_run=true 只做扫描+预检，不切换。
    ReloadResult Reload(bool dry_run, const std::vector<uint32_t>& only_workers);

    /// 切回上一次成功版本的快照。
    ReloadResult Rollback(const std::vector<uint32_t>& only_workers);

    Status      GetStatus() const;
    std::string WorkerVersion(uint32_t worker) const;

private:
    LuaReloadManager() = default;
    ~LuaReloadManager() = default;
    LuaReloadManager(const LuaReloadManager&)            = delete;
    LuaReloadManager& operator=(const LuaReloadManager&) = delete;

    ReloadResult ApplySnapshot(const SnapshotPtr& snap, bool dry_run,
                               const std::vector<uint32_t>& only_workers,
                               const std::string& action = "reload");
    SnapshotPtr  EnsureInitialSnapshot(std::string& err);

    struct State;
    static State& GetState();
};

} // namespace gb::lua_reload
} // export
