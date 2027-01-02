# Worker 与线程模型（worker）

一句话：**业务逻辑跑在 Worker 线程上，IO 线程只负责收发数据**。消息通过无锁队列投递给 Worker，
每个 Worker 有自己的 Lua 状态和定时器管理器，互不干扰。

## 目录里有什么

模块 `gb.runtime.worker` 独占本目录，文件扁平放置：主接口 `worker.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `worker.cppm`（主接口） | — | Worker / 线程池 / Lua 热重载 聚合模块 |
| `worker-core.cppm` | `:core` | Worker / WorkerManager / WorkerExecutor |
| `worker-lua_reload.cppm` | `:lua_reload` | Lua 热重载（gb::lua_reload） |
| `worker-sharding.cppm` | `:sharding` | 多逻辑 Worker 分片约定 |
| `worker-thread_pool.cppm` | `:thread_pool` | 抢占式线程池与调度器 |
| `worker-core-manager.cpp` | — | 实现单元（`module gb.runtime.worker;`） |
| `worker-core.cpp` | — | 实现单元（`module gb.runtime.worker;`） |
| `worker-lua_reload.cpp` | — | 实现单元（`module gb.runtime.worker;`） |

## 数据怎么流动

```
IO 线程收到消息
   └─ NetworkManager::Dispatch → Router::ResolveWorkerIndex(type, uid)
        │   uid == 0 → 主线程（Worker 0）
        │   其它 → 实体路由表查绑定；未绑定且是入口类消息则按 uid hash 兜底选 Normal Worker
        └─ Worker::Post(任务)  → concurrentqueue 无锁队列
             └─ Worker 线程帧循环取出执行（可能调 Lua 函数、发 RPC、起定时器）
```

`ServiceWorkerType`：`Normal=0`、`AI=1`、`Navigation=2`，由各服务注册的 resolver 按消息类型决定；没有默认的 `% 10000` 映射，未显式设置 resolver 的消息统一走 Normal Worker。
用 `WorkerManager::Instance()->GetCurWorker()` 可以拿到当前线程所属的 Worker。

## 多逻辑 Worker（分片）

每个 C++ 服务进程按 `resource/config/config.yml` 的 `worker.<service>` 起 N 个 Normal Worker（1..64，缺省 1），主线程 Worker 下标 0 只处理 `user_unique_id == 0` 的系统消息。`worker` 配置只在进程启动时读，改了要重启服务。

- 编号：分片编号 0..N-1 对应 Normal Worker 下标 1..N（`ShardWorkerIndex(key, N) = ShardIndexOf(key, N) + 1`）。`ShardIndexOf` 先做 64 位 SplitMix64 混合再取模，避免 Snowflake 玩家 ID 低 10 位恒为 0 时全部挤到 worker 1。
- 状态：用 `ShardSet<T>` 持有每片一份的业务对象，构造方法 `Build(N, factory)` 的 factory 拿到 `(shard, count)`；`At(shard)` 按分片取，`AtWorkerIndex(wi)` 按 Worker 下标取（0 或越界返回空）。同一片只由所属 Worker 线程访问，热路径不用加锁。
- 路由：`WorkerManager::NormalWorkerCount()` / `ShardWorkerIndex(key)` 给业务代码用；**TCP 与 NATS 入站共用同一个决策者** `Router::ResolveWorkerIndex(type, uid)`（Stateless 混合哈希后取模 / Stateful 实体表 / uid==0 主线程 / 未绑定丢弃），进目标 Worker 后再按 `meta.type` 查该槽位的回调表。详见 `cpp_services/component/middleware/nats/nats-dispatch.cppm`。
- 服务接入：`ServerApp` 调用虚函数 `CreateWorkerLogic(shard_index, shard_count)` 拿每片逻辑；在 `OnStartup()` 里取 `shards->At(shard_index)` 注册处理器或分片订阅。细节见 [NATS 路由规范·多逻辑 Worker 分片](../../../docs/NATS_ROUTING.md#5-多-worker-怎么分片)。

## 抢占式线程池（可选）

与 Worker 帧循环分离的重度计算资源，专门跑寻路、批量计算、加解密等数十毫秒级任务，**不参与消息路由**。

- 配置：**按服务名**写在 `config.yml` 的 `thread_pool:` 段，键必须是 `service_types` 登记的服务名，值范围 0..64：
  ```yaml
  thread_pool:
    scene: 2        # 只给 scene 起 2 条线程；gateway 不写就不启动
  ```
  未列出的服务、或写 `0` = **该进程不启动**，一条线程池线程都不创建；`1..64` = 该类服务进程预创建 N 条线程。
  `ServerApp::OnInit()` 在进程启动时按自身服务名读一次，改了要重启对应服务；服务名写错会直接启动失败。
- 生产现状：`config.yml` 目前只给 `scene` 配了 2 条线程，db/game/gateway 未配置（=0，不启动）；中间件（etcd 等）各有自己的线程池 / reactor，明确不使用它。
- `Execute` 返回 `bool`：未启用或已 `Stop()` 时返回 `false`、丢弃任务并计入 `gb_thread_pool_tasks_discarded_total`；`Stop()` 与并发 `Execute` 由生命周期互斥串行裁决，不会出现「Stop 排空后任务才入队、pending 永久+1」的丢失。
- `ThreadPoolScheduler::Dispatch` / `Post` 在线程池未启用时打印 WARN 并**内联执行**（回调语义不丢）；`Schedule<T>`（协程风格）未启用时**抛 `std::runtime_error`** 快速失败，不会让协程永久挂起。
- 所有协程 awaiter（`ThreadPool` / `etcd` / `RPC` / `HTTP` 及中间件 `Co*`）统一用 `gb.base.handoff` 的单原子状态机裁决挂起/恢复；回投发起 Worker 失败（Worker 关停/过载）时打 Error 日志并在当前线程内联恢复。
- 指标（admin `/metrics`，进程级）：`gb_thread_pool_enabled`、`gb_thread_pool_threads`、`gb_thread_pool_pending_tasks`、
  `gb_thread_pool_tasks_submitted_total` / `_executed_total` / `_discarded_total`、
  `gb_thread_pool_task_duration_seconds`。未启用也会登记 `enabled=0` / `threads=0`，便于确认"确实没启动"；
  Prometheus 侧用 `gb_build_info{app="..."}` / 抓取标签区分是哪个服务。
- 关闭：本进程启用时 Phase 2 在 `EnterShutdownMode` / `StopAndJoinWorkers` **之前**先 Drain 线程池（排干重度任务，其回投进入仍在运行的 Worker 队列）；未启用时跳过。Phase 3 的 `tp->Stop()` 仅作幂等兜底。

## Lua 状态与热重载

每个 Worker 持有独立的 `Script`（`sol::state`）。因此热重载必须**逐 Worker** 在自己的线程、帧边界切换，
不能跨线程替换状态。本模块为此提供：

| 能力 | 说明 |
|---|---|
| `GetLuaGeneration()` | 当前脚本代（初始 1，每次成功热重载 +1），用于给脚本创建的定时器打归属标签 |
| `ReloadLua(fingerprint, files, err)` | 执行切换：`OnHotLeave` → 新 `sol::state` + 沙箱 + 绑定 + 入口脚本（`cfg.entry`，默认 `server/<service>/main.lua`）→ `OnHotEnter` → 取消旧代定时器 → 切换 |
| `retired_scripts_` | 退役旧状态保留最近 8 个，避免在途异步回调访问已销毁的 `lua_State` |
| `SetupScript()` | 统一初始化路径：沙箱/完整库两套 + C++ 绑定 + 执行入口脚本内容；调试器按 `debug/start_debug.lua` 加载 |

完整热重载机制见 [Lua 与热重载](../../component/script/README.md)。

## 背压（队列满了怎么办）

- 阈值：`high_watermark_ = 4096`、`low_watermark_ = 2048`（可用 `SetBackpressureThresholds` 调整）。
- 队列 ≥ 高水位 → `overloaded_ = true`；排干到 < 低水位 → 恢复。
- 投递失败时**不丢消息**：`NetworkManager` 会暂停该连接读、按序暂存消息，Worker 排干后重投。
- 指标：`gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`、`gb_worker_pending_rpcs{worker}`、
  `gb_backpressure_paused_sessions`；另有每 1s 窗口汇总的线程运行指标 `gb_worker_cpu_percent{worker}`（0~100）、
  `gb_worker_tasks_per_second{worker}`、`gb_worker_frame_avg_ms{worker}`、`gb_worker_frame_max_ms{worker}`。
  详见 [网络模块](../../component/net/README.md) 与 [可观测模块](../../base/observability/README.md)。

## 关闭时的规矩

Worker 的清理必须在**所属线程**执行且幂等；`App` 的第 3 阶段会等所有 Worker 任务排空。
不要在 IO 线程直接销毁 Worker 的 Lua 状态。

## 相关测试

`tests/unit/worker/thread_pool_test.cpp`（初始化/并发投递/停止后丢弃任务、`size=0` 不启动、投递/执行/耗时/积压指标）、
`tests/unit/worker/sharding_test.cpp`（混合哈希分片、低 10 位恒 0 的 Snowflake ID 分布、`ShardSet`、按分片/Worker 下标访问、Router 选片与处理器槽位回退）、
`tests/unit/observability/metrics_instrumentation_test.cpp`（Worker 队列与背压指标）。
测试体系见 [测试手册](../../../tests/README.md)。
