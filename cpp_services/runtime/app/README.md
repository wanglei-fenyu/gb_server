# 应用生命周期（app）

一句话：**每个可执行程序都是 `App` 的子类**。`main()` 只做三件事——构造、Init、Run；
进程怎么启动、主循环怎么跑、怎么优雅退出，全在这里定义。

## 目录里有什么

模块 `gb.runtime.app` 独占本目录，文件扁平放置：主接口 `runtime_app.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `runtime_app.cppm`（主接口） | — | App 主循环基类、ServerAssembly 装配接口与 ServerApp 服务基类 |
| `runtime_app-application.cppm` | `:application` | App 主循环与优雅关闭阶段 |
| `runtime_app-assembly.cppm` | `:assembly` | ServerAssembly 装配钩子接口 |
| `runtime_app-server_app.cppm` | `:server_app` | DefaultWorkerLogic 与 ServerApp 服务基类 |
| `runtime_app-application.cpp` | — | 实现单元（`module gb.runtime.app;`） |
| `runtime_app-server_app.cpp` | — | 实现单元（`module gb.runtime.app;`） |

## 每个 main.cpp 长什么样

```cpp
int main(int argc, char* argv[]) {
    MyApp app(argc, argv);
    if (app.Init() != 0) return 1;   // 启动失败必须检查，否则会在清理时段错误
    app.Run();
    return 0;
}
```

命令行最少要传 `-t <app_type> -r <res_path>`，例如 `gateway_server -t 4 -r "../resource"`。
可选 `-i <实例号>`（1..100，端口 = `port_bases[kind] + app_type * port_stride + (实例号 - 1)`）、`-e <.env 路径>`（实例专属敏感信息）。
`ServerApp` 用 cxxopts 解析，按 `APP_TYPE` 与实例号去 `resource/config/config.yml` 的端口表找 IP/端口启动 TCP 服务；
同时读取同文件的 `worker.<服务名>`（1..64，缺省 1），用 `CreateWorkerLogic(shard_index, shard_count)` 为每片创建一个 Normal Worker 并注册到 Router；
每个 Worker 在自己的线程执行 `OnStartup()`。配置值来自 `.env` 的 `${KEY}` 展开。

## 生命周期钩子（写业务时往哪挂）

| 钩子 | 什么时候 |
|---|---|
| `OnInit()` | 初始化：读配置、建连接、起 admin、注册就绪探针 |
| `OnStartup()` | 全部就绪后：启动 Worker 业务逻辑、**启动 Lua watcher** |
| `OnUpdate()` / `OnTick()` | 帧循环内每帧 |
| `OnStopNetwork()` | 关闭第 2 阶段：停 watcher → 就绪置 false → 停 admin → 停业务网络/中间件 |
| `OnCleanup()` | 关闭第 4 阶段：逆序释放资源 |

`ServerApp::OnServerInit()` 是给子类留的扩展点（比如 DbServer 在这里起 HttpServer）。

## APP_TYPE 对照

| 值 | 常量 | 进程 | admin 端口（instance_id=1） |
|---|---|---|---|
| 1 | `APP_DB` | db_server | 30100 |
| 2 | `APP_GAME` | game_server | 30200 |
| 3 | `APP_SCENE` | scene_server | 30300 |
| 4 | `APP_GATEWAY` | gateway_server | 30400 |
| 5 | `APP_LOGIN` | login-server（Go） | —（`go_http` 18500） |
| 6 | `APP_MAIL` | mail-server（Go） | —（`go_http` 18600） |
| 7 | `APP_CHAT` | chat-server（Go） | —（`go_http` 18700） |

（连续枚举值即端口分块槽位，以 `types.h` 为准；`start_process.bat` 预设与之一致。）

## 优雅关闭：4 个阶段

1. 信号处理器只置停止标志，帧循环检测后推进状态机；
2. 停网络（先停 Lua watcher、就绪置 false、停 admin，再关业务网络与中间件）；
3. 排空 Worker 任务，清理在**所属线程**幂等执行；
4. 逆序 Cleanup：admin → server → worker → 线程池 → 信号处理器。

`ShutdownManager` 的实现见 [关闭与信号模块](../../base/ctrl/README.md)。

## 需要注意

- **`Init()` 失败也要清理**：失败时先逆序 Cleanup 再返回 -1，`main` 检查返回值并以退出码 1 结束；
  新增可执行文件请照抄上面的 `main` 写法，不要自己直接 `return -1`。
- 日志配置在 `OnInit` 里通过 `BuildLogOptions()` 读取 `config.yml` 的 `log:` 段，非法配置 fail-fast，见 [日志模块](../../base/log/README.md)。
- 就绪探针 `/readyz` 的 `server` 项由 `ServerApp` 注册，见 [可观测模块](../../base/observability/README.md)。
- 进程清单与启动方式见 [服务器进程说明](../../server/README.md)、[运维手册](../../../docs/operations/README.md)。
