# Lua 业务脚本（script）

一句话：**每个服务的业务逻辑写在 `script/server/<服务>/main.lua` 里，改完保存可以不用重启进程**。
开发机保存约 1 秒自动生效；线上改完原文件后执行一条 GM 命令生效。

> 想深入了解沙箱、钩子、回滚机制，看 [`cpp_services/component/script/README.md`](../cpp_services/component/script/README.md)（实现手册）。
> 本文件只讲"我该改哪个文件、改完怎么生效"。

## 目录里有什么

```
script/
├── common/
│   ├── main_worker.lua        # 主线程（Main Worker）通用入口，所有 C++ 服务共用
│   └── bootstrap.lua          # 各服务共用的引导示例：msgpack/timer 自测、RPC 注册、net.Listen
├── server/                    # 按服务分目录，目录名对齐 config.yml 的 service_types.name
│   ├── db/main.lua            # db_server 入口
│   ├── game/main.lua          # game_server 入口
│   ├── scene/main.lua         # scene_server 入口
│   └── gateway/main.lua       # gateway_server 入口
├── debug/
│   ├── start_debug.lua        # LuaPanda 调试器启动脚本（仅 debug=true 加载，127.0.0.1:8828）
│   └── LuaPanda.lua           # LuaPanda 调试器本体
└── README.md
```

| 文件 | 作用 |
|---|---|
| `server/<服务>/main.lua` | **服务入口（Normal Worker）**：每个业务分片 Worker 启动和热重载时执行；本服务的网络/HTTP/RPC/NATS/timer 注册写在这里 |
| `common/main_worker.lua` | **主线程入口（Main Worker，worker=0）**：所有 C++ 服务共用，只放全局/控制面逻辑；由 `lua.main_entry` 指定，留空默认用它 |
| `common/*.lua` | 多个服务共用的库或引导示例，入口里用 `require("common.bootstrap")` 加载 |
| `debug/start_debug.lua` | LuaPanda 调试器启动脚本，仅开发模式（`debug=true`）加载 |
| `debug/LuaPanda.lua` | LuaPanda 调试器本体 |

**入口是怎么确定的**：`config.yml` 的 `lua.dir`（默认 `../script`）是脚本根，`lua.entry` 是入口（相对根目录）：

| 服务 | APP_TYPE | 缺省入口（`lua.entry` 留空时） |
|---|---|---|
| `db_server` | 1 (`APP_DB`) | `server/db/main.lua` |
| `game_server` | 2 (`APP_GAME`) | `server/game/main.lua` |
| `scene_server` | 3 (`APP_SCENE`) | `server/scene/main.lua` |
| `gateway_server` | 4 (`APP_GATEWAY`) | `server/gateway/main.lua` |

`lua.entry` 非空时所有服务都用它（一般只在排障/特殊部署时指定）。Go 服务（`login`、`mail`、`chat`）不加载 Lua。

**主线程入口**由 `config.yml` 的 `lua.main_entry` 单独配置（相对脚本根目录）：留空时所有 C++ 服务的主线程
都加载 `common/main_worker.lua`；也可以随时填任意路径（例如临时改成 `server/<服务>/main.lua` 让主线程也跑
业务脚本）来切换，改配置后重启该服务生效。普通 Worker 与主线程的入口互相独立，热重载时各自重新加载自己的入口。

**加新模块**：在 `script/common/` 或 `script/server/<服务>/` 下建 `.lua`，用 `require("common.xxx")` /
`require("server.<服务>.xxx")` 加载即可——生产沙箱下 `require` 只允许加载脚本根目录内的模块
（拒绝 `..`、绝对路径、C 扩展）。

**历史测试脚本**：原来散在 `script/` 的 8 个手工/旧版测试脚本已迁到 [`tests/lua/legacy/`](../tests/lua/legacy/)
（仅作参考，不参与自动测试；现行 Lua 测试在 `tests/lua/unit/` 与 `tests/lua/integration/`）。

## 改完怎么生效

### 开发机（Debug，`watch=true`）

1. 改本服务的 `server/<服务>/main.lua` 或任意子目录 `.lua`（含 `common/`），Ctrl+S 保存；
2. 约 1 秒（500ms 轮询 + 400ms 去抖）自动生效；
3. 日志里看到 `[LuaReload] switched to src#xxxxxxxx` 与 `action=reload ... result=ok` 就成功了
   （启动日志中 `[Lua] initialized ... entry=server/<服务>/main.lua` 可确认入口）。

语法写错时预检会拦截，打印 `precheck failed: <入口或文件>:<行>: ...`，**旧版本继续服务**，改对再保存即可。

### 线上（Release，`watch=false`）

改完线上 `script/` 里的原文件后，手动触发（admin 端口，instance_id=1：db 30100 / game 30200 / scene 30300 / gateway 30400）：

```bash
# ① 预检：只编译不切换
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"dry_run":true}'

# ② 灰度一个 Worker
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"workers":[0]}'

# ③ 全量
curl -X POST http://127.0.0.1:30400/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# ④ 不对就回滚到上一次成功版本
curl -X POST http://127.0.0.1:30400/admin/lua/rollback \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# ⑤ 看当前/上次版本
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/admin/lua/status
```

示例端口是 gateway（30400）；scene 改 30300、game 改 30200、db 改 30100。
多进程/多机需要逐个端口、逐台下发同一条命令（各服务入口不同，脚本目录相同）。
每次操作都会写审计日志 `[Admin] op=lua.reload|rollback ...`。

## 沙箱下能写什么（生产 `debug=false`）

| 可用 | 不可用 |
|---|---|
| `base`、`string`、`table`、`math`、`bit32`、`coroutine`、`utf8` | `io`、`debug`、`ffi`、`jit` |
| `os.time` / `os.clock` / `os.date` | `os.execute`、`os.remove`、`os.getenv` |
| `require` 加载脚本目录内 `.lua` | `load` / `loadstring` / `loadfile` / `dofile` / `string.dump` |
| `log.Info/Error/Warning`、`timer.Register`、`net.Listen`、`http.Get`、`redis.*`、`pg.*`、`nats.*`、`etcd.*`、`msgpack.*` | 加载 C 扩展（`package.loadlib`）、`package.cpath` |

一句话：**脚本只能算逻辑、读写业务数据，碰不到操作系统和文件**。

## 需要保存状态怎么办

热重载会重建整个 Lua 状态，入口脚本里的全局变量、闭包计数器会清零。在**入口脚本**里导出两个可选函数：

```lua
function OnHotLeave()
    -- 旧状态销毁前：把要保留的数据写到 Redis / PG 或交给 C++ 侧
end

function OnHotEnter()
    -- 新入口脚本跑通后：把数据读回来、重建动态状态
    log.Info("lua hot-reloaded")
end
```

不写也能热更，只是状态不保留。注册类（`net.Listen`、`http.Get`、`timer.Register` 等）框架会在
执行新入口脚本时自动重新注册，不用自己处理。

## 边界

- 能热更：所有 `.lua` 逻辑（含定时器回调、HTTP/RPC/NATS 处理器），`common/` 与 `server/<服务>/` 内均可。
- 不能热更：C++ 绑定签名变化、Lua C 扩展（如 `socket.core`）、跨版本保留的 Lua 全局状态（用钩子）。
- 切换点在 Worker 帧边界；正在处理的异步回调会先跑完旧状态，旧状态延迟释放（最多保留 8 个）。
- 详细机制与验证记录见 [实现手册](../cpp_services/component/script/README.md)、[运维手册](../docs/operations/README.md)。
