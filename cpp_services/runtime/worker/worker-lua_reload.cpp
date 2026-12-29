module;
#include <source_location>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <thread>

#include <string>
#include <vector>
#include <memory>
#include <map>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <sol/sol.hpp>
#include <lua.hpp>
#include <asio.hpp>
#include <asio/error.hpp>
#include <functional>
#include <concurrentqueue.h>
#include <condition_variable>
#include <unordered_set>
#include <unordered_map>
#include <limits>
#include <async_simple/Executor.h>
#include <async_simple/coro/Lazy.h>
#include <coroutine>
#include <optional>
#include <type_traits>
module gb.runtime.worker;
import gb.base.config;
import gb.base.define;
import gb.base.log;
import gb.base.metrics;
import gb.base.misc;
import gb.base.security;
import gb.base.timer;
import gb.script.core;
namespace gb::lua_reload
{

namespace
{

namespace fs = std::filesystem;

std::mutex g_cfg_mutex;
Config     g_cfg;
bool       g_cfg_loaded = false;
/// 当前服务名（ServerApp 构造期间写入；GetConfig 首次加载时用于推导缺省入口）
std::string g_service_name;

/// 入口脚本相对路径归一化：反斜杠转 `/`、去掉前导 `./`，空值回退 fallback。
std::string NormalizeEntry(std::string entry, const char* fallback = "main.lua")
{
    for (char& c : entry)
    {
        if (c == '\\')
            c = '/';
    }
    while (entry.rfind("./", 0) == 0)
        entry.erase(0, 2);
    if (entry.empty())
        entry = fallback;
    return entry;
}

constexpr const char* kDefaultMainEntry = "common/main_worker.lua";

Config LoadConfigFromDisk(const std::string& service_name)
{
    Config cfg;
    cfg.debug       = gb::kMyDebugMode;
    cfg.watch       = cfg.debug;
    cfg.script_root = ResPath::Instance()->FindResPath("../script");
    // 缺省入口：server/<service>/main.lua；无服务上下文（测试等）时保持 Config 默认 main.lua
    if (!service_name.empty())
        cfg.entry = "server/" + service_name + "/main.lua";

    auto* loader = gb::config::ConfigLoader::Instance();
    std::string err;
    if (!loader->Load(err))
        return cfg; // 配置缺失/非法由启动流程统一 fail-fast，这里保持缺省行为

    (void)loader->GetBool("lua.watch", cfg.watch, err, false);
    (void)loader->GetBool("lua.debug", cfg.debug, err, false);
    int v = 0;
    if (loader->GetInt("lua.watch_interval_ms", v, 100, 10000, err, false))
        cfg.watch_interval_ms = v;
    if (loader->GetInt("lua.debounce_ms", v, 50, 5000, err, false))
        cfg.debounce_ms = v;
    std::string dir;
    if (loader->GetString("lua.dir", dir, err, false) && !dir.empty())
        cfg.script_root = ResPath::Instance()->FindResPath(dir.c_str());
    std::string entry;
    if (loader->GetString("lua.entry", entry, err, false) && !entry.empty())
        cfg.entry = NormalizeEntry(entry);
    // 主线程入口：lua.main_entry 留空/缺省 → common/main_worker.lua；非空可随时外部切换
    cfg.main_entry = kDefaultMainEntry;
    std::string main_entry;
    if (loader->GetString("lua.main_entry", main_entry, err, false) && !main_entry.empty())
        cfg.main_entry = NormalizeEntry(main_entry, kDefaultMainEntry);
    return cfg;
}

std::string NowText()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

std::string ResolveRoot()
{
    std::string root = GetConfig().script_root;
    for (char& c : root)
    {
        if (c == '\\')
            c = '/';
    }
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    return root;
}

} // namespace

std::string ResolveWorkerEntry(const Config& cfg, bool is_main_worker)
{
    if (is_main_worker)
        return cfg.main_entry.empty() ? kDefaultMainEntry : cfg.main_entry;
    return cfg.entry;
}

const Config& GetConfig()
{
    std::lock_guard<std::mutex> lock(g_cfg_mutex);
    if (!g_cfg_loaded)
    {
        g_cfg        = LoadConfigFromDisk(g_service_name);
        g_cfg_loaded = true;
    }
    return g_cfg;
}

void SetServiceName(const std::string& name)
{
    std::lock_guard<std::mutex> lock(g_cfg_mutex);
    if (!g_cfg_loaded)
        g_service_name = name;
}

void OverrideConfigForTest(const Config& cfg)
{
    std::lock_guard<std::mutex> lock(g_cfg_mutex);
    g_cfg                = cfg;
    g_cfg.entry          = NormalizeEntry(cfg.entry);
    g_cfg.main_entry     = NormalizeEntry(cfg.main_entry, kDefaultMainEntry);
    g_cfg_loaded         = true;
}

std::string Snapshot::ShortVersion() const
{
    if (fingerprint.size() < 8)
        return "src#unknown";
    return "src#" + fingerprint.substr(0, 8);
}

bool ScanScripts(const std::string& root, Snapshot& out, std::string& err)
{
    out = Snapshot{};
    if (root.empty())
    {
        err = "脚本根目录为空";
        return false;
    }
    std::error_code ec;
    if (!fs::is_directory(root, ec))
    {
        err = "脚本根目录不存在: " + root;
        return false;
    }

    std::vector<std::pair<std::string, fs::path>> entries;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec))
            continue;
        if (it->path().extension() != ".lua")
            continue;
        std::string rel = fs::relative(it->path(), root, ec).generic_string();
        if (ec || rel.empty() || rel.find("..") != std::string::npos)
            continue;
        entries.emplace_back(std::move(rel), it->path());
    }
    if (ec)
    {
        err = "扫描脚本目录失败: " + ec.message();
        return false;
    }
    if (entries.empty())
    {
        err = "脚本目录下没有 .lua 文件: " + root;
        return false;
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    std::string merged;
    for (const auto& [rel, path] : entries)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            err = "读取脚本失败: " + path.generic_string();
            return false;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string content = ss.str();
        if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
            static_cast<unsigned char>(content[1]) == 0xBB &&
            static_cast<unsigned char>(content[2]) == 0xBF)
            content.erase(0, 3); // 去掉 UTF-8 BOM，避免 Lua 编译报错
        merged += rel;
        merged.push_back('\0');
        merged += content;
        merged.push_back('\0');
        out.files.emplace(std::move(rel), std::move(content));
    }
    out.fingerprint = gb::security::Sha256Hex(merged);
    return true;
}

bool CompileSnapshot(const Snapshot& snap, std::string& err)
{
    sol::state lua;
    lua.open_libraries(sol::lib::base);
    lua_State* L = lua.lua_state();
    for (const auto& [rel, content] : snap.files)
    {
        const std::string chunk = "@" + rel;
        const int         rc    = luaL_loadbufferx(
            L, content.data(), content.size(), chunk.c_str(), "t");
        if (rc != LUA_OK)
        {
            const char* msg = lua_tostring(L, -1);
            err = rel + ": " + (msg ? msg : "lua compile failed");
            lua_pop(L, 1);
            return false;
        }
        lua_pop(L, 1); // 丢弃已编译 chunk
    }
    return true;
}

// ── 状态 ──────────────────────────────────────────────────────────────────

struct LuaReloadManager::State
{
    mutable std::mutex status_mutex;
    SnapshotPtr        current;
    SnapshotPtr        last_good;
    std::string        last_action;
    std::string        last_result;
    std::string        last_time;
    std::map<uint32_t, std::string> worker_versions;
    std::map<uint32_t, std::string> worker_version_labels;

    std::mutex         reload_mutex;
    std::atomic<bool>  watcher_stop{false};
    std::thread        watcher;
    bool               watcher_running = false;
};

LuaReloadManager::State& LuaReloadManager::GetState()
{
    static State state;
    return state;
}

LuaReloadManager& LuaReloadManager::Instance()
{
    static LuaReloadManager mgr;
    return mgr;
}

SnapshotPtr LuaReloadManager::EnsureInitialSnapshot(std::string& err)
{
    auto& st = GetState();
    {
        std::lock_guard<std::mutex> lock(st.status_mutex);
        if (st.current)
            return st.current;
    }
    Snapshot snap;
    if (!ScanScripts(ResolveRoot(), snap, err))
        return nullptr;
    auto ptr = std::make_shared<Snapshot>(std::move(snap));
    {
        std::lock_guard<std::mutex> lock(st.status_mutex);
        if (!st.current)
            st.current = ptr;
    }
    return ptr;
}

// ── 应用快照 ──────────────────────────────────────────────────────────────

ReloadResult LuaReloadManager::ApplySnapshot(const SnapshotPtr& snap,
                                             bool dry_run,
                                             const std::vector<uint32_t>& only_workers,
                                             const std::string& action)
{
    ReloadResult result;
    result.dry_run = dry_run;
    result.to      = snap->ShortVersion();

    std::lock_guard<std::mutex> reload_lock(GetState().reload_mutex);
    auto& st = GetState();

    {
        std::lock_guard<std::mutex> slock(st.status_mutex);
        result.from = st.current ? st.current->ShortVersion() : "";
    }

    if (dry_run)
    {
        result.ok = true;
        {
            std::lock_guard<std::mutex> slock(st.status_mutex);
            st.last_action = action;
            st.last_result = "dry_run_ok";
            st.last_time   = NowText();
        }
        return result;
    }

    // 组装目标 worker 列表：不指定即全部（main=0 + 普通 worker 1..N）
    auto* wm = WorkerManager::Instance();
    std::vector<uint32_t> targets;
    if (only_workers.empty())
    {
        if (wm->GetMainWorker())
            targets.push_back(0);
        const auto& normal = wm->GetWorkers();
        for (size_t i = 0; i < normal.size(); ++i)
            targets.push_back(static_cast<uint32_t>(i + 1));
    }
    else
    {
        for (const uint32_t idx : only_workers)
        {
            if (std::find(targets.begin(), targets.end(), idx) == targets.end())
                targets.push_back(idx);
        }
    }
    if (targets.empty())
    {
        result.error = "no worker available";
        return result;
    }

    for (const uint32_t idx : targets)
    {
        WorkerOutcome outcome;
        outcome.worker = idx;
        auto worker = wm->GetWorker(idx);
        if (!worker)
        {
            outcome.error = "worker not found";
            result.workers.push_back(std::move(outcome));
            continue;
        }

        auto done     = std::make_shared<std::promise<std::pair<bool, std::string>>>();
        auto future   = done->get_future();
        const auto fp = snap->fingerprint;
        const auto files = snap->files;
        const bool posted = worker->Post([worker, fp, files, done]() {
            std::string err;
            bool ok = worker->ReloadLua(fp, files, err);
            done->set_value({ok, std::move(err)});
        });
        if (!posted)
        {
            outcome.error = "post reload task failed";
            result.workers.push_back(std::move(outcome));
            continue;
        }
        if (future.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
        {
            outcome.error = "reload timed out waiting worker";
            result.workers.push_back(std::move(outcome));
            continue;
        }
        auto [ok, err] = future.get();
        outcome.ok     = ok;
        outcome.error  = err;
        result.workers.push_back(std::move(outcome));
    }

    result.ok = true;
    for (const auto& o : result.workers)
    {
        if (!o.ok)
        {
            result.ok = false;
            if (result.error.empty())
                result.error = "worker " + std::to_string(o.worker) + ": " + o.error;
        }
    }

    auto& reg = gb::metrics::Metrics::Instance().LuaReload();
    reg.OnReload(result.ok ? "ok" : "fail");

    {
        std::lock_guard<std::mutex> slock(st.status_mutex);
        st.last_action = action;
        st.last_result = result.ok ? "ok" : ("fail: " + result.error);
        st.last_time   = NowText();

        if (result.ok)
        {
            if (st.current)
                st.last_good = st.current;
            st.current = snap;

            for (const auto& o : result.workers)
            {
                if (!o.ok)
                    continue;
                st.worker_versions[o.worker] = snap->ShortVersion();
                const std::string idx_label = std::to_string(o.worker);
                auto old_it = st.worker_version_labels.find(o.worker);
                if (old_it != st.worker_version_labels.end() && old_it->second != snap->ShortVersion())
                {
                    reg.SetVersion(idx_label, old_it->second, false);
                }
                st.worker_version_labels[o.worker] = snap->ShortVersion();
                reg.SetVersion(idx_label, snap->ShortVersion(), true);
            }
        }
    }

    if (result.ok)
        gb::log::Info(std::source_location::current(), "[LuaReload] action={} from={} to={} workers={} result=ok",
                 action, result.from, result.to, result.workers.size());
    else
        gb::log::Error(std::source_location::current(), "[LuaReload] action={} from={} to={} workers={} result=fail error={}",
                  action, result.from, result.to, result.workers.size(), result.error);
    return result;
}

// ── 对外接口 ──────────────────────────────────────────────────────────────

ReloadResult LuaReloadManager::Reload(bool dry_run, const std::vector<uint32_t>& only_workers)
{
    ReloadResult result;
    std::string err;
    Snapshot snap;
    if (!ScanScripts(ResolveRoot(), snap, err))
    {
        result.error = err;
        result.ok    = false;
        gb::log::Error(std::source_location::current(), "[LuaReload] action=reload scan failed: {}", err);
        return result;
    }
    auto snap_ptr = std::make_shared<Snapshot>(std::move(snap));

    if (auto init = EnsureInitialSnapshot(err); !init)
    {
        // 初始快照失败（启动时脚本目录不可读）时仍允许本次候选继续
        gb::log::Warn(std::source_location::current(), "[LuaReload] initial snapshot unavailable: {}", err);
    }

    if (!CompileSnapshot(*snap_ptr, err))
    {
        result.error   = "compile failed: " + err;
        result.ok      = false;
        result.dry_run = dry_run;
        result.to      = snap_ptr->ShortVersion();
        {
            std::lock_guard<std::mutex> lock(GetState().status_mutex);
            GetState().last_action = "reload";
            GetState().last_result = "fail: " + result.error;
            GetState().last_time   = NowText();
        }
        gb::metrics::Metrics::Instance().LuaReload().OnReload("fail");
        gb::log::Error(std::source_location::current(), "[LuaReload] action=reload to={} precheck failed: {}", result.to, result.error);
        return result;
    }

    result = ApplySnapshot(snap_ptr, dry_run, only_workers, "reload");
    if (!result.to.empty())
        result.to = snap_ptr->ShortVersion();
    return result;
}

ReloadResult LuaReloadManager::Rollback(const std::vector<uint32_t>& only_workers)
{
    ReloadResult result;
    result.ok = false;
    std::string err;

    // 读取并校验 last_good（无需磁盘扫描）
    auto& st = GetState();
    SnapshotPtr target;
    {
        std::lock_guard<std::mutex> slock(st.status_mutex);
        target = st.last_good;
        result.from = st.current ? st.current->ShortVersion() : "";
    }
    if (!target)
    {
        result.error = "no last-good snapshot to rollback";
        gb::log::Warn(std::source_location::current(), "[LuaReload] action=rollback rejected: {}", result.error);
        return result;
    }
    if (!CompileSnapshot(*target, err))
    {
        result.error = "rollback snapshot compile failed: " + err;
        gb::log::Error(std::source_location::current(), "[LuaReload] action=rollback: {}", result.error);
        return result;
    }
    result = ApplySnapshot(target, false, only_workers, "rollback");
    result.to = target->ShortVersion();
    return result;
}

Status LuaReloadManager::GetStatus() const
{
    auto& st = GetState();
    std::lock_guard<std::mutex> lock(st.status_mutex);
    Status s;
    s.current     = st.current ? st.current->ShortVersion() : "";
    s.last_good   = st.last_good ? st.last_good->ShortVersion() : "";
    s.watch       = GetConfig().watch;
    s.last_action = st.last_action;
    s.last_result = st.last_result;
    s.last_time   = st.last_time;
    return s;
}

std::string LuaReloadManager::WorkerVersion(uint32_t worker) const
{
    auto& st = GetState();
    std::lock_guard<std::mutex> lock(st.status_mutex);
    auto it = st.worker_versions.find(worker);
    return it == st.worker_versions.end() ? "" : it->second;
}

// ── watcher（仅 debug/配置 watch=true 时运行）─────────────────────────────

void LuaReloadManager::StartWatcher()
{
    auto& st = GetState();
    // 无论是否开启 watch，都在启动阶段记录初始脚本快照（作为首次 reload 的 last-good）
    std::string err;
    if (auto init = EnsureInitialSnapshot(err); !init)
        gb::log::Warn(std::source_location::current(), "[LuaReload] initial snapshot unavailable: {}", err);

    const auto cfg = GetConfig();
    if (!cfg.watch)
        return;
    if (st.watcher_running)
        return;

    st.watcher_stop.store(false);
    st.watcher_running = true;
    st.watcher = std::thread([]() {
        auto& state = GetState();
        const auto& cfg = GetConfig();
        const auto root = ResolveRoot();
        const auto interval = std::chrono::milliseconds(cfg.watch_interval_ms);
        const auto debounce = std::chrono::milliseconds(cfg.debounce_ms);

        std::string last_seen_fp;
        std::string last_attempt_fp;
        std::chrono::steady_clock::time_point change_at{};
        bool pending = false;

        gb::log::Info(std::source_location::current(), "[LuaReload] watcher started root={} interval_ms={} debounce_ms={}",
                 root, cfg.watch_interval_ms, cfg.debounce_ms);

        while (!state.watcher_stop.load())
        {
            std::this_thread::sleep_for(interval);
            if (state.watcher_stop.load())
                break;

            Snapshot snap;
            std::string scan_err;
            if (!ScanScripts(root, snap, scan_err))
                continue;

            if (snap.fingerprint != last_seen_fp)
            {
                last_seen_fp = snap.fingerprint;
                change_at    = std::chrono::steady_clock::now();
                pending      = true;
            }
            if (!pending)
                continue;
            if (std::chrono::steady_clock::now() - change_at < debounce)
                continue;
            pending = false;

            if (last_seen_fp == last_attempt_fp)
                continue;
            {
                auto current = Instance().EnsureInitialSnapshot(scan_err);
                if (current && current->fingerprint == last_seen_fp)
                {
                    last_attempt_fp = last_seen_fp;
                    continue;
                }
            }

            last_attempt_fp = last_seen_fp;
            gb::log::Info(std::source_location::current(), "[LuaReload] change detected to={}", snap.ShortVersion());
            Instance().Reload(false, {});
        }
        gb::log::Info(std::source_location::current(), "[LuaReload] watcher stopped");
    });
}

void LuaReloadManager::StopWatcher()
{
    auto& st = GetState();
    if (!st.watcher_running)
        return;
    st.watcher_stop.store(true);
    if (st.watcher.joinable() && st.watcher.get_id() != std::this_thread::get_id())
        st.watcher.join();
    st.watcher_running = false;
}

} // namespace gb::lua_reload
