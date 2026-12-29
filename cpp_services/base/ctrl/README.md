# 关闭与信号（ctrl）

一句话：**进程收到 Ctrl+C / SIGTERM 后怎么优雅停下来**，由这里的状态机定义。
原则：信号处理器只置标志，真正的清理工作放回主循环按阶段做。

## 目录里有什么

模块 `gb.base.ctrl` 独占本目录，文件扁平放置：主接口 `ctrl.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `ctrl.cppm`（主接口） | — | 关闭阶段编排（ShutdownManager）与信号处理（SignalHandler） |
| `ctrl-shutdown.cppm` | `:shutdown` | ShutdownManager 四阶段关闭编排 |
| `ctrl-signal.cppm` | `:signal` | SignalHandler 进程信号捕获 |
| `ctrl-shutdown.cpp` | — | 实现单元（`module gb.base.ctrl;`） |
| `ctrl-signal.cpp` | — | 实现单元（`module gb.base.ctrl;`） |

## 四个阶段

| 阶段 | 做什么 | 对应 `App` 钩子 |
|---|---|---|
| 1 | 信号处理器置标志，帧循环检测后推进状态机 | — |
| 2 | 停网络：先停 Lua watcher → 就绪置 false → 停 admin → 关业务 Server/HTTP/中间件 | `OnStopNetwork()` |
| 3 | 排空：等 Worker 任务排空，清理在所属线程幂等执行 | — |
| 4 | 清理：逆序释放 admin → server → worker → 线程池 → 信号处理器 | `OnCleanup()` |

`DbServer` 等带额外 HTTP/中间件的子类会在第 2 阶段提前关闭自己的资源，避免被网络层回调时拿到悬垂引用。

## 两条容易出错的约束

- **`App::Init()` 失败必须先清理**：失败时按逆序 `Cleanup` 后再返回 -1，`main` 检查 `app.Init() != 0`
  后打印错误并以退出码 1 结束，否则 Worker/线程池线程可能访问已析构的静态对象导致退出段错误。
- **`Server::Stop()` 不提前释放 IO 池**：`cpp_services/component/net/io/io-server.cpp` 把 `io_service_pool` 与维护线程保留到析构，
  避免 HTTP / Redis / PG 子类在回调里遇到悬垂引用。

## 怎么用

一般不需要直接调用：`App` 已经接好 `SignalHandler` 与 `ShutdownManager`。
需要自定义清理动作时，在子类的 `OnStopNetwork` / `OnCleanup` 里写，或向 `ShutdownManager` 注册阶段回调。
`ForceShutdown()` 用于紧急推进；`NextPhase()` 可手动推进（测试用）。

## 相关测试

`tests/unit/ctrl/shutdown_test.cpp`：初始状态、四阶段顺序与重入推进、手动 `NextPhase`、
`ForceShutdown`、幂等与带超时等待。见 [应用生命周期](../../runtime/app/README.md) 与 [网络模块](../../component/net/README.md)。
