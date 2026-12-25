# 关闭与信号（ctrl）

一句话：**进程收到 Ctrl+C / SIGTERM 后怎么优雅停下来**，由这里的状态机定义。
原则：信号处理器只置标志，真正的清理工作放回主循环按阶段做。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `shutdown.h` / `shutdown.cpp` | `ShutdownManager`：四阶段状态机、回调注册、`NextPhase` / `ForceShutdown`、带超时等待 |
| `signal_handler.h` / `signal_handler.cpp` | `SignalHandler`：捕获系统信号，只置停止标志 |

## 四个阶段

| 阶段 | 做什么 | 对应 `App` 钩子 |
|---|---|---|
| 1 | 信号处理器置标志，帧循环检测后推进状态机 | — |
| 2 | 停网络：先停 Lua watcher → 就绪置 false → 停 admin → 关业务 Server/HTTP/中间件 | `OnStopNetwork()` |
| 3 | 排空：等 Worker 任务排空，清理在所属线程幂等执行 | — |
| 4 | 清理：逆序释放 admin → server → worker → 线程池 → 信号处理器 | `OnCleanup()` |

`LoginApp` / `DbServer` 会在第 2 阶段提前关闭各自的 HTTP 与中间件，避免子类悬垂引用。

## 为什么以前会崩

`App::Init()` 失败时原先直接 `return -1`，而线程池/Worker 线程还在访问已析构的静态对象，
导致段错误（退出码 139）。现在按逆序 `Cleanup` 后返回 -1，各 `main` 检查 `app.Init() != 0`
后打印错误并以退出码 1 结束。实测 gateway/login/db 均可在 0.01~1.5 秒内退出码 0。

另外 `src/network/io/server.cpp` 的 `Stop()` 保留 `io_service_pool` 与维护线程至析构，
避免 HTTP / Redis / PG 子类在被网络层回调时拿到悬垂引用。

## 怎么用

一般不需要直接调用：`App` 已经接好 `SignalHandler` 与 `ShutdownManager`。
需要自定义清理动作时，在子类的 `OnStopNetwork` / `OnCleanup` 里写，或向 `ShutdownManager` 注册阶段回调。
`ForceShutdown()` 用于紧急推进；`NextPhase()` 可手动推进（测试用）。

## 相关测试

`tests/unit/shutdown_test.cpp`：初始状态、四阶段顺序与重入推进、手动 `NextPhase`、
`ForceShutdown`、幂等与带超时等待。见 [应用生命周期](../app/README.md) 与 [网络模块](../network/README.md)。
