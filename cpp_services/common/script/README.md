# Lua 模块：脚本怎么加载、沙箱管什么、热重载怎么生效

一句话：**业务脚本放 `script/`，改完原文件即可热更**——开发机保存约 1 秒自动生效，线上用一条 GM 命令触发，
失败不切换、成功可回滚，生产模式下脚本碰不到操作系统。

相关代码：`cpp_services/common/script/lua_sandbox.*`、`lua_reload.*`、`script.*`、`cpp_services/common/worker/worker.*`、`cpp_services/common/observability/admin_server.cpp`。

## 1. 入口脚本怎么选

每个 Worker 启动/热重载时执行一个入口脚本，规则在 `lua_reload::ResolveWorkerEntry(cfg, is_main)`：

| Worker 类型 | 配置键 | 默认入口 |
|---|---|---|
| 普通业务 Worker（1..N） | `lua.entry` | `server/<服务>/main.lua`（db / game / scene / gateway） |
| 主线程 Worker（0） | `lua.main_entry` | `common/main_worker.lua` |

- `entry` / `main_entry` 都相对脚本根目录 `lua.dir`（默认 `../script`），用 `/` 分隔；路径会被归一化，拒绝 `..` 和绝对路径。
- 主线程入口是**所有 C++ 服务共用的通用脚本**，不放具体业务；也可以随时在 `config.yml` 里把 `main_entry` 改成任意路径切换（改完重启该服务生效）。
- 主线程与普通 Worker 的入口互相独立，热重载时各自重新加载自己的入口。
- Go 服务（login / mail / chat）不加载 Lua。

## 2. 配置（`resource/config/config.yml` 的 `lua:` 段）

```yaml
# 开发：保存 script/ 下任意 .lua 约 1s 自动生效，完整标准库 + LuaPanda
lua: { watch: true, debug: true, watch_interval_ms: 500, debounce_ms: 400, dir: ../script, entry: "", main_entry: "" }

# 线上：不监听文件，GM 命令触发，生产沙箱
lua: { watch: false, debug: false, watch_interval_ms: 500, debounce_ms: 400, dir: ../script, entry: "", main_entry: "" }
```

| 键 | 默认（Debug / Release） | 说明 |
|---|---|---|
| `watch` | `true` / `false` | 是否轮询脚本目录并自动热载（默认跟随 `MY_DEBUG_MODE`） |
| `debug` | `true` / `false` | `true`：完整标准库 + `socket.core` + LuaPanda；`false`：生产沙箱 |
| `watch_interval_ms` | 500 | 轮询间隔，100..10000（越界截断） |
| `debounce_ms` | 400 | 文件变更去抖窗口 |
| `dir` | `../script` | 脚本根目录（相对 resource 根解析） |
| `entry` | `""`（按服务推导） | 普通 Worker 入口，见上表 |
| `main_entry` | `""`（用 `common/main_worker.lua`） | 主线程入口 |

没配 `lua:` 段时取代码默认值（`debug = MY_DEBUG_MODE`、`watch = debug`）。线上部署建议显式写 `watch: false`、`debug: false`。
脚本目录分层：`script/common/`（公共库，如 `main_worker.lua`、`bootstrap.lua`）、`script/server/<服务>/main.lua`（各服务入口）、
`script/debug/`（LuaPanda，仅 `debug=true` 加载）。

## 3. 生产沙箱（`debug=false`）能写什么

| 能力 | 生产沙箱 | 开发（`debug=true`） |
|---|---|---|
| `base` / `string` / `table` / `math` / `bit32` / `coroutine` / `utf8` | 保留 | 保留 |
| `io` / `debug` / `ffi` / `jit` | 不打开（全局置 nil） | 全开 |
| `os` | 只留 `time`、`clock`、`date` | 全量 |
| `load` / `loadstring` / `loadfile` / `dofile` / `string.dump` | 禁用 | 可用 |
| `package.loadlib` / `package.cpath` | 剥离，只留 preload + Lua 两个 searcher | 可用 |
| `require` | 只允许脚本根目录内 `.lua`；拒绝 `..`、绝对路径、反斜杠、非法字符、空名 | 原有 `package.path` |
| `socket.core` / LuaPanda | 不加载 | 加载（缺失只告警） |

实现上由 `lua_sandbox::OpenLibraries(state, debug)` 只打开必要库，再跑一段内嵌 Lua prelude 收掉危险入口；
生产模式另用 `ConfigureRequire` 把 `package.path` 限定在 `<root>/?.lua;<root>/?/init.lua`。加固脚本执行失败直接抛异常，不静默降级。

`log.Info/Warning/Error` 的文件名和行号由 `lua_log_source.cpp` 用 Lua C API（`lua_getstack`/`lua_getinfo`）取调用帧，
不依赖 `debug` 库，所以沙箱里也能正常打印 `文件:行号`。测试环境用 `SetTestCompat(true)` 打开完整标准库，不影响生产。

## 4. 热重载怎么工作

```
触发：开发模式 watcher 轮询（watch=true）｜ 线上 POST /admin/lua/reload
  └─ LuaReloadManager::Reload(dry_run, workers)
       ├─ 扫描 root 下全部 *.lua → 内容快照 + sha256 → 版本号 src#<前8位>
       ├─ 在临时 Lua 状态里把全部脚本预检编译一遍（不执行）→ 失败直接返回 file:line，旧版本不动
       ├─ dry_run=true 到此结束
       └─ 逐 Worker 在帧边界切换：
            OnHotLeave()（可选）→ 新建 sol::state（沙箱 + 绑定 + 新入口脚本）
            → OnHotEnter()（可选）→ 取消旧脚本代定时器 → 换上新状态
```

- **失败不切换**：预检失败、入口脚本执行失败，都不会动任何 Worker，旧版本继续服务。
- **可回滚**：每次成功后把快照记为 `last_good`，`POST /admin/lua/rollback` 切回；没有 `last_good` 时回滚被拒绝。
- **旧状态延迟释放**：最近 8 个旧 `sol::state` 留在内存里（防在途异步回调悬空），超过后丢弃最早的。
- **状态不保留**：新版本是全新的 Lua 状态，全局变量/闭包计数器会清零；需要保留就用钩子。
- **定时器自动清理**：Lua 注册的定时器带 `owner = worker 的脚本代`，切换时只取消旧脚本代注册的，C++ 侧（`owner=0`）不受影响。
- **网络注册自动恢复**：`net.Listen` / `http` / `timer.Register` 等在新入口脚本执行时重新注册，立即生效。
- 版本标识：`src#<所有 .lua 合并后的 sha256 前 8 位>`。

### 钩子（可选）

在入口脚本里导出这两个全局函数即可，不导出就不调用：

```lua
function OnHotLeave()   -- 旧脚本销毁前：保存要保留的状态
    save_cache_to_redis()
end

function OnHotEnter()   -- 新入口脚本执行成功后：恢复状态
    load_cache_from_redis()
    log.Info("lua hot-reloaded")
end
```

`OnHotLeave` / `OnHotEnter` 报错只记告警，不回滚；入口脚本自身失败才是不切换。

### Watcher（仅 `watch=true`）

`ServerApp::OnStartup` 启动 watcher，`OnStopNetwork` / `OnCleanup` 停掉；启动时先记一次初始快照作为首次 reload 的 `last_good`。
线程每 `watch_interval_ms` 扫目录，发现 mtime/size/sha256 变化后等 `debounce_ms` 去抖再触发；预检失败只记日志，不反复重试。
每个进程各自 watcher，互不影响。

## 5. GM 命令（admin 端口）

所有命令走 admin 端口（实例 1：db 30100 / game 30200 / scene 30300 / gateway 30400），
需 `Authorization: Bearer $GB_ADMIN_TOKEN`，并写审计日志 `[Admin] op=lua.reload|rollback ...`。
多实例/多机需要逐个端口下发同一条命令。

```bash
# 预检（只编译不切换）
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"dry_run":true}'

# 灰度一个 Worker
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"workers":[0]}'

# 全量（不传 workers 或空数组）
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# 回滚到上次成功版本（也可带 workers 灰度）
curl -X POST http://127.0.0.1:30400/admin/lua/rollback \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# 当前版本 / last_good / watcher 状态
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/admin/lua/status
```

| 接口 | 请求体 | 响应 |
|---|---|---|
| `POST /admin/lua/reload` | `{"dry_run":bool,"workers":[int]}`（都可省） | `{"ok","dry_run","from","to","error","workers":[{"worker","ok","error"}]}`，失败 400 |
| `POST /admin/lua/rollback` | `{"workers":[int]}`（可省） | 同上，`from/to` 为回退前后版本 |
| `GET /admin/lua/status` | — | `{"current","last_good","watch","last_action","last_result","last_time"}` |

指标：`gb_lua_reload_total{result="ok|fail"}`、`gb_lua_version_info{worker,version}=1`。

## 6. 能热更什么、不能热更什么

| 能 | 不能 |
|---|---|
| 入口脚本、`common/`、任意 `.lua` 逻辑、定时器回调、HTTP/RPC/NATS 处理器 | C++ 绑定签名变化、Lua C 扩展（如 `socket.core`） |
| 通过钩子持久化后恢复的 Lua 状态 | 不写钩子就想跨版本保留的全局变量/闭包状态 |

- 切换点在 Worker 帧边界；正在跑的异步回调先用旧状态跑完。
- 开发模式：保存 `script/` 下任意 `.lua` → 约 1 秒 → 日志出现 `[LuaReload] switched to src#xxxxxxxx` 与 `action=reload ... result=ok`；
  启动日志里的 `entry=...` 可确认各 Worker 加载的入口。
- 线上：改原文件 → `dry_run` 预检 → `workers:[0]` 灰度 → `{}` 全量 → 有问题 `rollback`。

## 7. 测试

| 文件 | 覆盖 |
|---|---|
| `tests/unit/script/lua_sandbox_reload_test.cpp` | 沙箱开关、`require` 路径限制、指纹变化、预检定位、dry_run 与无 `last_good` 回滚拒绝、主线程入口默认与外部切换 |
| `tests/unit/timer/timer_test.cpp` | 定时器按 owner 批量取消 |
| `tests/lua/unit/`、`tests/lua/integration/` | Lua 侧接口（msgpack、net、proto、timer、log、注册、Redis/PG/NATS/etcd） |

完整跑法与基线见 [测试手册](../../../tests/README.md)。
