# Lua 模块：沙箱收紧与热重载（lua）

源码：`src/script/lua_sandbox.{h,cpp}`、`src/script/lua_reload.{h,cpp}`、`src/worker/worker.*`、
`src/timer/timer*`、`src/network/manager/network_manager.*`、`src/observability/admin_server.cpp`。
测试：`tests/unit/lua_sandbox_reload_test.cpp`、`tests/unit/timer_test.cpp`、`tests/lua/**`。

## 1. 设计要点

- **脚本以 `script/` 源文件为唯一来源**：没有版本目录、没有 `manifest.json`、不需要发布脚本；
  改完原文件即可热更。
- **两种触发方式**：debug 用 watcher 自动检测（约 1 秒生效）；release 关闭 watcher，用 GM 命令
  `POST /admin/lua/reload` 触发。
- **失败不切换**：先在临时 Lua 状态把全部脚本预检编译一遍，再逐 Worker 在帧边界切换；任一失败旧版本继续服务。
- **可回滚**：每次成功在内存保留 last-good 快照，`POST /admin/lua/rollback` 一键切回。
- **沙箱兜底**：生产模式关闭 `io/debug/ffi/jit`、`os` 只留时间函数、`require` 限定在脚本目录内。

## 2. 配置

`res/config/config.yml` 的 `lua:` 段（敏感信息不在这里，见 [配置说明](../../res/config/README.md)）：

```yaml
# 开发：改 script/ 下任意 .lua（common/ 或 server/<服务>/）保存后约 1s 自动生效，完整标准库 + LuaPanda
lua: { watch: true, debug: true, watch_interval_ms: 500, debounce_ms: 400, dir: ../script, entry: "" }

# 线上：不监听文件，GM 命令触发，生产沙箱
lua: { watch: false, debug: false, watch_interval_ms: 500, debounce_ms: 400, dir: ../script, entry: "" }
```

| 键 | 缺省（Debug / Release） | 说明 |
|---|---|---|
| `watch` | `true` / `false` | 是否轮询脚本目录自动热载（默认跟随 `MY_DEBUG_MODE`） |
| `debug` | `true` / `false` | `true`：完整标准库 + `socket.core` + `debug/start_debug.lua`；`false`：生产沙箱 |
| `watch_interval_ms` | 500 | 轮询间隔（100..10000，越界截断） |
| `debounce_ms` | 400 | 目录变更去抖窗口 |
| `dir` | `../script` | 脚本根目录（相对 res 根解析） |
| `entry` | `""`（自动推导） | 入口脚本（相对 `dir`，`/` 分隔）。留空按当前服务名推导：`db→server/db/main.lua`、`game→server/game/main.lua`、`scene→server/scene/main.lua`、`gateway→server/gateway/main.lua`；无服务上下文（单测）时回退 `main.lua` |

> 未配置 `lua:` 段时行为取代码缺省值（`src/script/lua_reload.cpp`：`debug = MY_DEBUG_MODE`、
> `watch = debug`，入口仍按服务名推导）。线上部署建议显式写 `watch: false`、`debug: false`。
>
> 脚本目录分层：`script/common/`（共用库/引导，如 `common.bootstrap`）、`script/server/<service>/main.lua`（各服务入口）、`script/debug/`（LuaPanda）。历史测试脚本归档在 `tests/lua/legacy/`。

## 3. 沙箱（`debug=false`）

### 3.1 标准库矩阵

| 能力 | 生产沙箱（`debug=false`） | 开发（`debug=true`） |
|---|---|---|
| `base` / `string` / `table` / `math` / `bit32` / `coroutine` / `utf8` / `package` | 保留 | 保留 |
| `io` / `debug` / `ffi` / `jit` | **不打开**（全局置 nil） | 按原行为全开 |
| `os` | 仅保留 `time`、`clock`、`date` | 全量 `os` |
| `os.execute/remove/rename/getenv/...` | 移除 | 可用 |
| `load` / `loadstring` / `loadfile` / `dofile` | 禁用（全局置 nil） | 可用 |
| `string.dump` | 禁用 | 可用 |
| `package.loadlib` / `package.cpath` | 剥离，仅保留 preload/Lua 两个 searcher | 可用 |
| `require` | 仅允许脚本根目录下的 `.lua`；拒绝 `..`、绝对路径、反斜杠、非法字符、空名 | 原有 `package.path` 行为 |
| `socket.core` / `debug/start_debug.lua`（LuaPanda） | 不加载 | 加载（缺失仅告警） |

实现方式：`OpenLibraries(sol::state&, bool debug)` 只打开必要库，随后执行内嵌 Lua prelude
（移除动态加载入口、收敛 `os`、剥离 `package`、包装 `require` 校验模块名）；`ConfigureRequire`
设置 `package.path = <root>/?.lua;<root>/?/init.lua`。加固 prelude 执行失败直接抛异常暴露，不静默降级。

`log.Info` / `log.Warning` / `log.Error` 的文件名和行号由 `src/script/lua_log_source.cpp` 提供：
用 Lua 核心 API `lua_getstack` / `lua_getinfo` 取调用帧（栈层 1 就是调用日志函数的那层 Lua 帧），
再作为 `spdlog::source_loc` 传给命名 logger，显示在日志 pattern 的 `%s:%#` 里。
这里不用 `debug.getinfo`，因为生产沙箱（`lua.debug=false`）会把 `debug` 置成 nil。
落盘路径规则见 [日志手册](../log/README.md)。

### 3.2 脚本加载路径（`Worker::SetupScript`）

```
Worker::InitLua()
  └─ 读取 <root>/<entry> 内容（entry = cfg.entry，默认 server/<service>/main.lua）
       └─ SetupScript(scriptPtr_, content, err)
            ├─ lua_sandbox::OpenLibraries(*sp, cfg.debug)
            ├─ 非 legacy（生产沙箱）: lua_sandbox::ConfigureRequire(*sp, root, err)
            ├─ _lua_(sp)                    — 注册 log/msgpack/proto/net/rpc/redis/pg/nats/etcd/timer/http 绑定
            ├─ legacy（debug=true 或测试兼容）: socket.core + debug/start_debug.lua
            └─ sp->LoadFromMemory(root + "/" + entry, content, err)
```

- `log` 绑定按值捕获 `scriptPtr`，文件名和行号由 `LuaLogSourceAt` 取，不依赖 `debug` 库。
- 单元测试通过 `gb::lua_sandbox::SetTestCompat(true)`（见 `tests/lua/lua_runner.cpp`）使用完整标准库，
  不影响生产；`tests/lua/**` 的 30 个集成用例与 40 个单元用例保持通过。

## 4. 热重载

### 4.1 完整流程

```
触发源：DevWatcher（watch=true，轮询 + 去抖）  |  POST /admin/lua/reload（GM 命令）
  └─ LuaReloadManager::Reload(dry_run, only_workers)
       ├─ ScanScripts(root)：递归扫描 *.lua → 内容快照 + sha256 指纹（版本号 src#xxxxxxxx）
       ├─ CompileSnapshot：临时 sol::state 编译全部脚本（不执行）→ 失败直接返回 file:line，旧版本不动
       ├─ dry_run=true：到此返回
       └─ 逐 Worker（默认全部，或 only_workers 指定）投递到 Worker 线程、帧边界执行：
            ├─ OnHotLeave()（旧脚本，可选；出错仅告警）
            ├─ 新建 sol::state：沙箱 + 绑定 + 新入口脚本 main.lua（使用快照内容）
            │    失败 → 取消新脚本代定时器，失败 state 放进 retired，旧版本继续服务
            ├─ OnHotEnter()（新脚本，可选；出错仅告警，不回滚）
            ├─ TimerManager::UnRegisterTimersByOwner(旧脚本代)
            ├─ scriptPtr_ = 新 state；旧 state 放进 retired（最多保留 8 个，防在途异步回调悬空）
            └─ LOG_INFO("[LuaReload] worker=N switched to src#xxxxxxxx (cancelled_old_timers=.. retired=..)")
       ├─ 成功后：last_good = 当前快照；记录 [LuaReload] action=reload from=.. to=.. workers=.. result=ok
       └─ 指标：gb_lua_reload_total{result="ok|fail"}、gb_lua_version_info{worker,version}=1
```

### 4.2 钩子（可选）

在入口脚本（`server/<service>/main.lua`）中导出两个全局函数即可；不导出则不调用：

```lua
-- 旧脚本销毁前执行：保存需要保留的状态（写 Redis/PG/落盘或交给 C++ 侧）
function OnHotLeave()
    save_player_cache_to_redis()
end

-- 新入口脚本执行成功后执行：恢复状态、重建动态数据
function OnHotEnter()
    load_player_cache_from_redis()
    log.Info("lua hot-reloaded")
end
```

- `OnHotLeave` 报错：记日志告警，继续切换。
- `OnHotEnter` 报错：记日志告警，不回滚（此时入口脚本的注册已生效）。
- 入口脚本自身执行失败或预检失败：**不切换任何 Worker，旧版本继续服务**。

### 4.3 Watcher（仅 `watch=true`）

- `ServerApp::OnStartup` 中调用 `LuaReloadManager::StartWatcher()`；启动时无论是否开启 watch 都会先
  记录一次初始脚本快照（作为首次 reload 的 last-good）。`OnStopNetwork` / `OnCleanup` 中 `StopWatcher()`。
- 线程每 `watch_interval_ms` 扫描目录；发现 mtime/size/sha256 变化后等待 `debounce_ms` 去抖，
  确认文件写完再触发 Reload。预检失败时只记录错误、不反复重试，旧版本继续服务。
- 进程间独立：db/game/gateway/login 各自 watcher。

### 4.4 GM 命令（admin 接口）

所有命令走 admin 端口（instance_id=1：db `30100` / game `30200` / scene `30300` / gateway `30400`），
需 `Authorization: Bearer $GB_ADMIN_TOKEN`，并写审计日志 `[Admin] op=lua.reload|rollback ...`。

```bash
# 预检（只编译不切换）
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"dry_run":true}'

# 灰度单个 Worker
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"workers":[0]}'

# 全量（不传 workers 或空数组）
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{}'

# 回滚到上次成功版本（可带 workers 灰度）
curl -X POST http://127.0.0.1:30400/admin/lua/rollback \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{}'

# 状态
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/admin/lua/status
```

| 接口 | 请求体 | 响应 |
|---|---|---|
| `POST /admin/lua/reload` | `{"dry_run":bool,"workers":[int]}`（均可省略/空） | `{"ok","dry_run","from","to","error","workers":[{"worker","ok","error"}]}`；失败返回 400 |
| `POST /admin/lua/rollback` | `{"workers":[int]}`（可省略） | 同上（`from/to` 为回退前后版本） |
| `GET /admin/lua/status` | — | `{"current","last_good","watch","last_action","last_result","last_time"}` |

版本标识：`src#<sha256 前 8 位>`（所有 `.lua` 文件内容合并指纹）。没有 last-good 时 rollback 拒绝并返回错误。

### 4.5 热重载相关的基础设施改造

| 位置 | 改造 |
|---|---|
| `src/timer/timer.h/.cpp`、`timer_manager.*` | `Timer` 增加 `owner_` 归属标签；`RegisterTimer/RegisterSystemTimer` 增加 `owner` 参数；新增 `UnRegisterTimersByOwner(owner)`（`owner=0` 的 C++ 定时器永不批量清理） |
| `src/timer/register_timer.cpp` | Lua 定时器注册传入 `worker->GetLuaGeneration()`，热重载时只取消旧脚本代定时器 |
| `src/worker/worker.h/.cpp` | 新增 `lua_generation_`（初始 1，成功切换 +1）、`GetLuaGeneration()`、`ReloadLua(fingerprint, files, err)`、退役状态列表 `retired_scripts_`（最多 8 个）、`SetupScript`、`RunLuaHook`；`InitLua` 改为从快照/磁盘读入口脚本（`cfg.entry`，默认 `server/<service>/main.lua`）内容并走 `SetupScript`，调试器路径为 `debug/start_debug.lua` |
| `src/app/server_app.cpp` | 构造期在 `-t` 合法后调 `gb::lua_reload::SetServiceName(AppTypeMgr::GetAppName(appType_))`，用于推导缺省入口 |
| `src/network/manager/network_manager.*` | `Freeze()` 后 `ListenOption`/`UnListen`/`RegisterOption`/`UnRegister` 写时复制发布新的只读快照，热重载重新注册 `net.Listen`/`net.Register` 立即生效（旧快照不释放，读端无锁安全） |
| `src/script/script.h/.cpp` | 新增 `LoadFromMemory(chunk_name, content, err)`：`luaL_loadbufferx(..., "t")`（仅文本）+ `lua_pcall`，错误返回 `@<root>/<entry>:line` 定位 |
| `src/script/register_script.cpp` | `register_log` 按值捕获 `scriptPtr`（避免重载后悬空引用），无 `debug` 库时退化普通日志 |
| `src/app/server_app.cpp` | `OnStartup` 启动 watcher；`OnStopNetwork`/`OnCleanup` 停止 watcher |
| `src/observability/admin_server.cpp` / `metric_help.cpp` | 三个 Lua 端点 + `gb_lua_*` 指标 HELP |

### 4.6 使用与边界

- **开发**：直接编辑本服务的 `script/server/<service>/main.lua` 或 `script/common/` 下 `.lua`，保存后约 1 秒（500ms 轮询 + 400ms 去抖）自动生效；
  日志出现 `[LuaReload] switched to src#xxxxxxxx` 与 `action=reload ... result=ok`，启动日志有 `entry=server/<service>/main.lua`。
- **线上**：改完原文件 → `dry_run` 预检 → `workers:[0]` 灰度 → `{}` 全量；有问题 `rollback`。
- **能热更**：所有 `.lua` 逻辑（入口脚本、`common/`、定时器回调、HTTP/RPC/NATS 处理器）。
- **不能热更**：C++ 绑定签名变化、C 扩展、需要跨版本保留的 Lua 全局/闭包状态（用钩子持久化恢复）。
- Lua 全局与闭包状态不跨版本保留；新状态是全新的 `sol::state`，`require` 模块整份重载，无旧模块缓存串味。
- 旧状态在内存中保留最近 8 个（避免在途异步回调悬空），超过后释放最早一个。
- 切换点在 Worker 帧边界；`OnHotEnter` 报错只告警不回滚；预检或入口脚本失败不切换任何 Worker。

## 5. 验证记录

- 单测：`tests/unit/lua_sandbox_reload_test.cpp`（5 cases / 50 assertions）覆盖沙箱、`require` 约束、指纹变化、
  预检编译定位、`dry_run`/无 last-good 回滚拒绝；`timer_test.cpp` 增加 owner 清理用例。
- 全量五套件：`[unit]` 126 / 1222、`[lua-unit]` 40、`[lua-integration]` 30、微基准 6、宏基准 3 / 3075，全通过。
- 实机冒烟（gateway_server）：
  - debug：保存 `script/server/gateway/main.lua` 约 1 秒后自动热载 2 个 Worker，`OnHotLeave`/`OnHotEnter` 正常；
  - 语法错误：watcher 预检拦截、旧版本继续服务、不反复重试；admin reload 返回 400 与 `compile failed: ...: ...`；
  - admin reload/rollback/status 与 `gb_lua_*` 指标正常；
  - `debug=false` 沙箱模式：`mode=sandbox` 启动正常，日志/定时器/热载正常，旧脚本代 60 秒定时器在重载时
    `cancelled_old_timers=1` 被取消且未触发。
