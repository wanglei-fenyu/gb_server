# Lua 业务脚本（script）

一句话：**业务逻辑写在 `main.lua` 里，改完保存可以不用重启进程**。
开发机保存约 1 秒自动生效；线上改完原文件后执行一条 GM 命令生效。

> 想深入了解沙箱、钩子、回滚机制，看 [`src/script/README.md`](../src/script/README.md)（实现手册）。
> 本文件只讲"我该改哪个文件、改完怎么生效"。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `main.lua` | **入口脚本**：启动时和热重载时都会执行，网络/HTTP/RPC/NATS/timer 注册通常写在这里 |
| `start_debug.lua` | LuaPanda 调试器启动脚本，仅开发模式（`debug=true`）加载，会开 `127.0.0.1:8828` |
| `LuaPanda.lua` | LuaPanda 调试器本体 |
| `test.lua`、`test_db.lua`、`db_test_lua_*.lua` | 历史手工测试脚本 |
| `unit_tests/*.lua` | 旧版 Lua 测试脚本（已被 `tests/lua/integration/` 取代，保留作参考） |

需要拆模块时，在 `script/` 下建子目录放 `.lua`，用 `require("xxx")` 加载即可——
生产沙箱下 `require` 只允许加载脚本根目录内的文件（拒绝 `..`、绝对路径、C 扩展）。

## 改完怎么生效

### 开发机（Debug，`watch=true`）

1. 改 `main.lua` 或任意子目录 `.lua`，Ctrl+S 保存；
2. 约 1 秒（500ms 轮询 + 400ms 去抖）自动生效；
3. 日志里看到 `[LuaReload] switched to src#xxxxxxxx` 与 `action=reload ... result=ok` 就成功了。

语法写错时预检会拦截，打印 `precheck failed: main.lua:<行>: ...`，**旧版本继续服务**，改对再保存即可。

### 线上（Release，`watch=false`）

改完线上 `script/` 里的原文件后，手动触发（admin 端口，instance_id=1：dbmgr 30000 / login 30300 / scene 30500 / gateway 30700）：

```bash
# ① 预检：只编译不切换
curl -X POST http://127.0.0.1:30700/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"dry_run":true}'

# ② 灰度一个 Worker
curl -X POST http://127.0.0.1:30700/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" \
  -d '{"workers":[0]}'

# ③ 全量
curl -X POST http://127.0.0.1:30700/admin/lua/reload \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# ④ 不对就回滚到上一次成功版本
curl -X POST http://127.0.0.1:30700/admin/lua/rollback \
  -H "Authorization: Bearer $GB_ADMIN_TOKEN" -H "Content-Type: application/json" -d '{}'

# ⑤ 看当前/上次版本
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30700/admin/lua/status
```

多进程/多机需要逐个端口、逐台下发同一条命令。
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

热重载会重建整个 Lua 状态，`main.lua` 里的全局变量、闭包计数器会清零。在 `main.lua` 里导出两个可选函数：

```lua
function OnHotLeave()
    -- 旧状态销毁前：把要保留的数据写到 Redis / PG 或交给 C++ 侧
end

function OnHotEnter()
    -- 新 main.lua 跑通后：把数据读回来、重建动态状态
    log.Info("lua hot-reloaded")
end
```

不写也能热更，只是状态不保留。注册类（`net.Listen`、`http.Get`、`timer.Register` 等）框架会在
执行新 `main.lua` 时自动重新注册，不用自己处理。

## 边界

- 能热更：所有 `.lua` 逻辑（含定时器回调、HTTP/RPC/NATS 处理器）。
- 不能热更：C++ 绑定签名变化、Lua C 扩展（如 `socket.core`）、跨版本保留的 Lua 全局状态（用钩子）。
- 切换点在 Worker 帧边界；正在处理的异步回调会先跑完旧状态，旧状态延迟释放（最多保留 8 个）。
- 详细机制与验证记录见 [实现手册](../src/script/README.md)、[运维手册](../docs/operations/README.md)。
