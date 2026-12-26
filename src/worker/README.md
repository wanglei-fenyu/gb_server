# Worker 与线程模型（worker）

一句话：**业务逻辑跑在 Worker 线程上，IO 线程只负责收发数据**。消息通过无锁队列投递给 Worker，
每个 Worker 有自己的 Lua 状态和定时器管理器，互不干扰。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `worker.h` / `worker.cpp` | 单个 Worker：任务队列、帧循环、Lua 状态（`Script`）、定时器管理器、背压水位 |
| `worker_manager.h` / `worker_manager.cpp` | 管理所有 Worker：创建 N 个普通 Worker + 1 个主 Worker，提供 `Post`/`GetCurWorker` |
| `worker_logic_interface.h` | `IWorkerLogic` 接口：`OnStartup` / `OnUpdate` / `OnTick` / `OnCleanup` |
| `thread_pool.h` / `thread_pool_scheduler.h` | 线程池与调度器（配合 async_simple 的异步执行器） |

## 数据怎么流动

```
IO 线程收到消息
   └─ NetworkManager::Dispatch → Router（按 MessageType % 10000 映射 ServiceWorkerType）
        └─ Worker::Post(任务)  → concurrentqueue 无锁队列
             └─ Worker 线程帧循环取出执行（可能调 Lua 函数、发 RPC、起定时器）
```

`ServiceWorkerType`：`Normal=0`、`AI=1`、`Navigation=2`。
用 `WorkerManager::Instance()->GetCurWorker()` 可以拿到当前线程所属的 Worker。

## Lua 状态与热重载

每个 Worker 持有独立的 `Script`（`sol::state`）。因此热重载必须**逐 Worker** 在自己的线程、帧边界切换，
不能跨线程替换状态。本模块为此提供：

| 能力 | 说明 |
|---|---|
| `GetLuaGeneration()` | 当前脚本代（初始 1，每次成功热重载 +1），用于给脚本创建的定时器打归属标签 |
| `ReloadLua(fingerprint, files, err)` | 执行切换：`OnHotLeave` → 新 `sol::state` + 沙箱 + 绑定 + 入口脚本（`cfg.entry`，默认 `server/<service>/main.lua`）→ `OnHotEnter` → 取消旧代定时器 → 切换 |
| `retired_scripts_` | 退役旧状态保留最近 8 个，避免在途异步回调访问已销毁的 `lua_State` |
| `SetupScript()` | 统一初始化路径：沙箱/完整库两套 + C++ 绑定 + 执行入口脚本内容；调试器按 `debug/start_debug.lua` 加载 |

完整热重载机制见 [Lua 与热重载](../script/README.md)。

## 背压（队列满了怎么办）

- 阈值：`high_watermark_ = 4096`、`low_watermark_ = 2048`（可用 `SetBackpressureThresholds` 调整）。
- 队列 ≥ 高水位 → `overloaded_ = true`；排干到 < 低水位 → 恢复。
- 投递失败时**不丢消息**：`NetworkManager` 会暂停该连接读、按序暂存消息，Worker 排干后重投。
- 指标：`gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`、`gb_worker_pending_rpcs{worker}`、
  `gb_backpressure_paused_sessions`。详见 [网络模块](../network/README.md) 与 [可观测模块](../observability/README.md)。

## 关闭时的规矩

Worker 的清理必须在**所属线程**执行且幂等；`App` 的第 3 阶段会等所有 Worker 任务排空。
不要在 IO 线程直接销毁 Worker 的 Lua 状态。

## 相关测试

`tests/unit/thread_pool_test.cpp`（初始化/并发投递/停止后丢弃任务）、
`tests/unit/metrics_instrumentation_test.cpp`（Worker 队列与背压指标）。
测试体系见 [测试手册](../../tests/README.md)。
