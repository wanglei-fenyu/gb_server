# 网络层（network）

一句话：**网络层负责把 TCP/KCP 收到的字节变成一个合法的、能分发给 Worker 的消息，再把回包发回去**。
校验、背压、路由、RPC、连接指标都在这里；业务逻辑不碰这些。

## 目录速览

| 目录 | 模块 | 分片（`<模块名>-<分片>.cppm`） | 做什么 |
|---|---|---|---|
| `base/` | `gb.net.base` | —（单文件模块） | asio 类型别名与端点辅助 |
| `io/` | `gb.net.io` | `protocol` / `pack` / `io_pool` / `timer_worker` / `session` / `listener` / `server` / `client` | 连接与收发：IO 线程池、定时器、`Session`、Listener/KcpListener、`Server`/`Client` |
| `message_stream/` | `gb.net.stream` | `protocol` / `flow_control` / `transport` / `message_stream` | 帧格式与校验（`protocol`）、流控（`flow_control`）、TCP/SSL/KCP 传输（`transport`）、分片重组与粘包（`message_stream`） |
| `http/` | `gb.net.http` | `status` / `utility` / `lock` / `crypto` / `api` / `server` / `https` | HTTP/HTTPS 服务端、统一 JSON 应答；手册见 [http/README.md](http/README.md) |
| 上层 `runtime/network/` | `gb.runtime.network` | `util` / `rpc` / `network_manager` | `NetworkManager`：消息分发、Worker 投递、背压暂停/恢复、RPC 收件箱 |
| 上层 `runtime/router/` | `gb.runtime.router` | `lock_free_table` / `route_table` / `router` | `Router` 与无锁路由表：决定一条消息交给哪个 Worker / 哪个会话 |
| 上层 `runtime/http/` | `gb.runtime.http` | `await` / `client` / `lua_bridge` | `Client<HTTP>`/`Client<HTTPS>` 客户端、HTTP 协程等待器（`await`）与 Lua 路由桥 |

每个模块独占一个目录：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `.cpp` 扁平放置；
外部统一 `import <主模块>;`，分片之间用 `import :<分片>;`（仅模块内部可见）。

**边界**：本层只放通用的收发与路由机制。业务领域的数据契约按载体归位，
例如 Redis 上的 `<cluster>:slices` 片归属契约与快照在 [middleware/etcd](../middleware/README.md)，
scene 进程内「片 ID → Worker」的全局映射是进程专属状态，在 `cpp_services/server/scene/core/slice_worker/scene_core-slice_worker.cpp`，
都不放进 `network/router/`。

## 一条消息怎么走

```
TCP/KCP 收到字节
  └─ MessageStream 读出帧（校验帧头）→ 解码 Meta（固定 30 字节）→ ReadMeta 校验
       └─ NetworkManager::Dispatch 按 Meta::mode 分三路：
            Msg(0)      → Router::ResolveWorkerIndex → 对应 Worker 的 ListenMap → 业务回调
            Request(1)  → 同上，走 RpcInterfaceMap，处理完按原路回 Response
            Response(2) → 按 SequenceId（worker_index + local_seq）找到 pending → Done
```

- **Worker 槽位**：`Meta` 里的目标工作线程由 `Router::ResolveWorkerIndex(type, uid)` 决定；`uid == 0` 是系统消息，落主线程（槽位 0）；未注册处理器时也回退槽位 0。
- **玩家消息分片**：同一玩家（或同一场景实体）始终落到同一个 Worker，TCP 与 NATS 入站统一由 `Router::ResolveWorkerIndex(type, uid)` 决策（Stateless 等价 `key % N`，Stateful 查实体路由表），见 [NATS 路由规范・多 Worker 怎么分片](../../../docs/NATS_ROUTING.md#5-多-worker-怎么分片)。
- **丢弃有原因**：`gb_messages_dropped_total{reason}`，取值 `invalid_meta / no_worker / no_handler / no_rpc_handler / unknown_worker`。

## 帧校验规则（`message_header.h` / `message_meta.h`）

```cpp
#define MESSAGE_HEAD_MAGIC 322122u
inline constexpr int64_t MESSAGE_MAX_META_SIZE    = 1024;             // Meta 上限
inline constexpr int64_t MESSAGE_MAX_MESSAGE_SIZE = 16 * 1024 * 1024; // meta + data 上限
```

`ValidateMessageHeader(header, &reason)` 依次检查：魔数 == 322122、`meta_size/data_size >= 0`、`message_size > 0`、
`meta_size <= 1024`、`message_size <= 16MB`、`data_size <= 16MB - meta_size`、`meta_size + data_size == message_size`。

`ReadMeta(input, meta, meta_size)` 只接受固定长度（`#pragma pack(1)`）：
`kMetaWireSize = sizeof(Meta) = 30`（`MsgMode(1) + user_unique_id(8) + type(4) + compress_type(1) + method(8) + sequence(8)`）。
TCP/KCP 帧与 NATS 载荷前缀都是这 30 字节，长度单一；trace 不走 Meta，NATS 侧走消息头
`X-Trace-Id`，TCP/KCP 帧不传播帧内 trace（见 [可观测模块](../../base/observability/README.md)）。

**约定**：传输层允许 `meta_size = 0` 的纯数据帧，但这类帧进不了业务分发（`ReadMeta` 失败 → 断链）；
任何校验失败都必须断开连接，不能继续解析后面的字节，避免畸形包拖死进程。

## 背压：宁可暂停读，不丢消息

- 每个 Worker 有高/低水位（默认高 4096、低 2048，`SetBackpressureThresholds` 可调）：
  队列 ≥ 高水位 → `overloaded_ = true`，排干到 < 低水位 → 恢复。
- `NetworkManager::SubmitOrBackpressure`：投递成功直接返回；目标 Worker 过载导致投递失败时，
  暂停来源连接的读（`session->PauseReceive()`），把重试函数挂到 `paused_sessions_[session]`，
  同一连接这次读出来的多条消息按原顺序保留。
- Worker 排干后 `ResumeBackpressuredSessions()` 按顺序重投，全部成功再恢复读；
  重投只调 Worker 投递接口，不回 IO 线程，避免互相等死锁。
- 流控配额（`message_stream/flow_controller.*`）：读写配额扣减/充值，`pause_read` / `resume_read` 保存和恢复状态。
- 指标：`gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`（1=过载）、`gb_worker_pending_rpcs{worker}`、`gb_backpressure_paused_sessions`。

## 路由与 RPC

- 路由表 `LockFreeRouteTable` 用 `atomic<shared_ptr<...>>` 快照发布：Bind/Unbind/Freeze/Lookup 并发安全，读端不加锁，写端改完整体换快照。
- `ListenMap` / `RpcInterfaceMap` 每个 Worker 槽位各一份（槽位 0 = 主线程 + 全局兜底）；注册时按当前线程所属 Worker 归位。
- RPC 响应靠 `sequence` 里的 `worker_index + local_seq` 回到发起它的 Worker；`method` 用 `MD5Hash64(method)` 映射成 `uint64`。
- 热重载后的重新注册能立即生效：`NetworkManager` 冻结后写入走写时复制，见 [Lua 与热重载](../script/README.md)。
- RPC 指标：`gb_rpc_calls_total`、`gb_rpc_completed_total`、`gb_rpc_duration_seconds`（只统计成功完成）、
  `gb_rpc_timeout_total`、`gb_rpc_cancelled_total`、`gb_rpc_failed_total`（发送前就失败，如无 session / 无 timer）。

## 连接与优雅关闭

- 连接指标：`gb_connections_total/current`、`gb_messages_received_total`、`gb_messages_bytes_received_total`、
  `gb_messages_sent_total`、`gb_messages_bytes_sent_total`、`gb_messages_send_failed_total`，清单见 [可观测模块](../../base/observability/README.md)。
- 关闭分 4 阶段（`cpp_services/base/ctrl/shutdown.*` + `App::Stop`）：置停止标志 → 停网络（watcher/就绪/admin/业务 Server/中间件）→ 排空 Worker 任务 → 逆序清理。
  细节见 [ctrl 手册](../../base/ctrl/README.md)。
- `App::Init()` 失败时也会先逆序清理再返回，`main` 打印错误并以退出码 1 结束，不再出现退出阶段段错误。

## 想改这里时看哪些测试

| 改动 | 用例 |
|---|---|
| 帧头 / Meta | `tests/unit/network/protocol_test.cpp`、`tests/unit/network/framing_test.cpp` |
| 背压 / 流控 | `tests/unit/network/flow_controller_test.cpp`、`metrics_instrumentation_test.cpp` |
| 路由表 / 分片 | `route_table_test.cpp`、`route_test.cpp`、`sharding_test.cpp` |
| 连接与收发指标 | `metrics_test.cpp`、`metrics_instrumentation_test.cpp` |
| 吞吐性能 | `tests/microbench/`、`tests/macrobench/echo_bench.cpp` |

跑法和基线见 [测试手册](../../../tests/README.md)；指标定义见 [observability](../../base/observability/README.md)。
