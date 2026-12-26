# 网络与协议模块（network）

覆盖传输帧校验、连接生命周期与优雅关闭、背压流控、消息分发与路由、RPC 以及相关指标。
源码：`src/network/io/`、`src/network/message_stream/`、`src/network/manager/`、`src/network/router/`、
`src/network/rpc/`、`src/buffer/`、`src/worker/`。测试：`tests/unit/protocol_test.cpp`、
`framing_test.cpp`、`route_table_test.cpp`、`flow_controller_test.cpp`、`backpressure` 相关用例、
`metrics_instrumentation_test.cpp`、`macrobench/echo_bench.cpp`。

## 1. 协议健壮性修复

### 1.1 消息头（`src/network/message_stream/message_header.h`）

```cpp
#define MESSAGE_HEAD_MAGIC 322122u
inline constexpr int64_t MESSAGE_MAX_META_SIZE    = 1024;          // 单条 meta 上限
inline constexpr int64_t MESSAGE_MAX_MESSAGE_SIZE = 16 * 1024 * 1024; // 整条消息（meta+data）上限
```

`ValidateMessageHeader(header, &reason)` 逐项校验：

1. 魔数匹配（`magic_str_value == 322122`）；
2. `meta_size >= 0`、`data_size >= 0`、`message_size > 0`（拒绝负数/零长度，修复原先 `message_size=-24` 触发死循环）；
3. `meta_size <= 1024`，且 `message_size <= 16MB`、`data_size <= 16MB - meta_size`（防止加法溢出与超大缓冲）；
4. `meta_size + data_size == message_size`（三段一致）。

**约定**：传输层允许 `meta_size = 0` 的纯数据帧（通用传输能力）；进入业务分发时 `ReadMeta` 仍会校验
`meta_size == sizeof(Meta)`，非法帧断链。校验失败时调用方必须断开连接，不能继续解析后续字节。

### 1.2 元信息读取（`src/network/io/message_meta.h`）

`ReadMeta(input, meta, meta_size)`：严格要求 `meta_size == sizeof(Meta)`（30 字节，`#pragma pack(1)`：
`MsgMode(1) + user_unique_id(8) + type(4) + compress_type(1) + method(8) + sequence(8)`）；检查
`input != nullptr`、`Next()` 返回数据非空且 `size >= meta_size`；`memcpy` 只拷贝 `sizeof(Meta)`，
多余字节 `BackUp` 退回；任何不满足返回 false（分发层计入 `gb_messages_dropped_total{reason="invalid_meta"}` 并断链）。

### 1.3 其他传输层修复

| 位置 | 问题 | 修复 |
|---|---|---|
| `src/network/io/listener.*` | accept 错误直接关闭监听 | accept 失败退避重试，监听保持；仅退出时关闭 |
| `src/network/io/kcp_listener.*` | 会话表并发访问风险 | 会话表加锁 |
| `src/network/io/server.cpp` | 监听维护与 Stop 可能死锁 | 监听维护用 `try_lock` 避免与 Stop 互锁；`Stop()` 保留 `io_service_pool`/维护线程至析构，避免 HTTP/Redis/PG 子类悬垂引用 |
| `src/network/io/io_service_pool.cpp` | `GetWorker` 边界判定 | 修正索引边界；IoWorker 以条件变量有界排干，不再向 `io_context` 挂兜底定时器 |
| `src/network/io/session.cpp`、`message_stream` | 畸形帧/背压/断开 | 见第 1、4 节 |

实机验证：向 gateway TCP 发送 9 类畸形包（错误 magic、负长度、超大 meta/ message、长度不一致等）全部断链且进程存活。

## 2. 优雅关闭（4 阶段）

`ShutdownManager`（`src/ctrl/shutdown.*`）+ `App::Stop`（`src/app/app.cpp`）：

1. 信号处理器仅置停止标志（`SignalHandler` 不再直接做重活），帧循环检测后推进状态机；
2. 停网络：`OnStopNetwork` 中先停 Lua watcher、就绪标志置 false、停 admin，再关业务 Server/HTTP/中间件（`LoginApp`/`DbServer` 在此提前关闭各自 HTTP/中间件）；
3. 排空：`WorkerManager` 等 Worker 任务排空，Worker 清理在**所属线程**幂等执行；
4. 清理：`OnCleanup` 逆序释放（admin → server → worker → 线程池 → 信号处理器）。

失败路径修复：`App::Init()` 中 `OnInit` 失败或信号初始化失败时，原先直接 `return -1`，`main` 退出时
线程池/Worker 线程仍在访问已析构静态对象导致段错误（退出码 139）；现按逆序 `Cleanup` 后返回 `-1`，
各 `main` 检查 `app.Init() != 0` 打印错误并以退出码 `1` 退出。实测 gateway/login/db 均可在 0.01~1.5s 内退出码 0。

## 3. 消息分发与丢弃指标

`NetworkManager::Dispatch`（`src/network/manager/network_manager.cpp`）按 `Meta::mode` 分发：

| mode | 路径 | 无处理器时 |
|---|---|---|
| `Msg (0)` | `Router::ResolveWorkerIndex(type, uid)` → 按目标 Worker 槽位取 `ListenMap`（未注册回退槽位 0）→ `listen_func` | 无 Worker：`no_worker`；无处理器：`gb_messages_dropped_total{reason="no_handler"}` |
| `Request (1)` | `ResolveWorkerIndex` → 按目标槽位取 `RpcInterfaceMap`（未注册回退槽位 0）→ `rpc_listen_fun` | 无 Worker：`no_worker`；无处理器：`no_rpc_handler` |
| `Response (2)` | 解码 `SequenceId`（worker_index + local_seq）→ `TakePendingRpc` → `Done` | 目标 Worker 不存在：`unknown_worker` |

- `Meta` 解析失败：`gb_messages_dropped_total{reason="invalid_meta"}`。
- 连接与消息指标：`gb_connections_total/current`、`gb_messages_received_total`、`gb_messages_bytes_received_total`
  （传输层 `ServerImpl::OnReceived`，LoopbackServer 同样覆盖）、`gb_messages_sent_total`、`gb_messages_bytes_sent_total`、
  `gb_messages_send_failed_total`（`Session::on_sent/on_send_failed`）。详见 [可观测模块指标清单](../observability/README.md)。

## 4. 背压（不丢包）

- Worker 背压阈值：`high_watermark_ = 4096`、`low_watermark_ = 2048`（`src/worker/worker.h`，可按需
  `SetBackpressureThresholds` 调整）。队列长度 ≥ 高水位置 `overloaded_ = true`，排干到 < 低水位恢复 false。
- `NetworkManager::SubmitOrBackpressure(session, attempt)`：
  - 投递成功直接返回；
  - 投递失败（目标 Worker 过载）→ `session->PauseReceive()` 暂停来源连接读，把重试函数追加到
    `paused_sessions_[session]`（同一会话本次读回调拆出的多条消息按原顺序保留，不丢弃）；
  - Worker 排干后 `ResumeBackpressuredSessions()` 按顺序重投，全部成功后恢复读；`bp_mutex_` 保护，重投只调用
    Worker 投递接口不回调 IO 线程，避免死锁；
  - 指标：`gb_backpressure_paused_sessions`（gauge，暂停/恢复时同步更新）、`gb_worker_overloaded{worker}`、`gb_worker_queue_depth{worker}`。
- 流控：`src/network/message_stream/flow_controller.*` 提供读写配额与 `pause_read`/`resume_read`，
  单元测试覆盖配额扣减/充值欠债/并发不超发。

## 5. 路由与 RPC

- `LockFreeRouteTable`（`src/network/router/lock_free_route_table.h`）改用 `atomic<shared_ptr<...>>` 快照：
  Bind/Unbind/Freeze/Lookup 并发安全，快照隔离；4 读线程 + 200 轮改写并发用例通过。
- RPC 指标（`src/network/rpc/rpc_call.*`、`network_manager.cpp`）：

  | 指标 | 触发点 |
  |---|---|
  | `gb_rpc_calls_total` | `CallImpl` 存入 pending RPC 后 |
  | `gb_rpc_completed_total` / `gb_rpc_duration_seconds` | `Done` 时按 `now - start_time_` 记录（仅成功完成） |
  | `gb_rpc_cancelled_total` | `Cancel` |
  | `gb_rpc_timeout_total` | 超时投递到 Worker 后 |
  | `gb_rpc_failed_total` | 发送前失败（无 session、无可用 timer 等） |

- RPC 请求/响应路由：`method` 由 `MD5Hash64(method)` 映射；响应通过 `sequence` 携带 `worker_index + local_seq` 回原 Worker。
- 多逻辑 Worker：`ListenMap` / `RpcInterfaceMap` 每个 Worker 槽位一份（槽位 0 是主线程兼全局兜底），注册按当前线程所属 Worker 归位；`Router::PickWorker` 与 NATS 分片订阅使用同一套 `key % N`，详见 [NATS 路由规范·多逻辑 Worker 分片](../../docs/NATS_ROUTING.md#5-多逻辑-worker-分片进程内)。
- 注册表热更新支持见 [Lua 与热重载](../script/README.md)（`NetworkManager` 冻结后写时复制）。

## 6. 定时器与日志相关修复

- `TimerManager`（`src/timer/timer_manager.cpp`）：定时器回调执行加 `try/catch`，单个回调异常不影响整轮；
  增加 `owner` 归属标签与 `UnRegisterTimersByOwner`（供 Lua 热重载清理旧脚本代定时器，见 [Lua 与热重载](../script/README.md)）。
- 日志：`LOG_*` 在命名 logger（`gb_log`）未初始化时回退到默认 logger，避免无头单元测试空指针崩溃。
- `strutil::format`：结果短于 SSO capacity 时返回空串的问题已修（`src/misc/util_string.h`）。

## 7. 测试与验证

| 文件 | 覆盖 |
|---|---|
| `tests/unit/protocol_test.cpp` | `ValidateMessageHeader` 合法/非法（魔数/负数/零长度/超上限/溢出/长度不一致）、`ReadMeta` 合法与 6 类非法输入、Meta/Header 紧凑布局 |
| `tests/unit/framing_test.cpp` | 真实 TCP 栈帧：合法投递、分片重组、粘包顺序、`meta_size=0` 纯数据帧、5 类畸形帧断链、半帧断开恢复、8 客户端并发 |
| `tests/unit/route_table_test.cpp` | 路由表 Bind/Unbind/Freeze/Lookup、覆盖拆分、快照隔离、并发改写 |
| `tests/unit/flow_controller_test.cpp` | 配额扣减/耗尽/充值、`pause_read`/`resume_read`、并发不超发 |
| `tests/unit/shutdown_test.cpp` | 四阶段顺序与重入推进、`ForceShutdown`、幂等与等待 |
| `tests/unit/timer_test.cpp` | 一次性/循环/系统定时器、到期顺序、回调异常隔离、关闭拒绝注册、按 owner 清理 |
| `tests/unit/metrics_instrumentation_test.cpp` | 连接/消息/字节计数与断链回落、RPC 无会话失败、NATS 未连接丢弃 |
| `tests/microbench/protocol_bench.cpp`、`buffer_bench.cpp`、`route_hash_msgpack_bench.cpp` | 协议校验、缓冲与压缩吞吐、路由/MD5/msgpack 基准 |
| `tests/macrobench/echo_bench.cpp` | 回环 TCP 全栈 ping-pong RTT、流水线吞吐、多连接并发 |

基线：`[unit]` 126 cases / 1222 assertions、`[microbench]` 6 cases、`[macrobench]` 3 cases / 3075 assertions 全通过；
实机 gateway 畸形包全部断链且进程存活。
