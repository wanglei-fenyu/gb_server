# 中间件模块（middleware）

一句话：**服务器连外部存储和消息总线的地方**——Redis、PostgreSQL、NATS、ETCD 四种客户端，
每种都有「C++ 实现」和「Lua 绑定」两层。业务代码和 Lua 脚本不直接碰第三方库，统一用这里的接口。

## 目录速览

| 子目录 | 做什么 | 主要文件 |
|---|---|---|
| `redis/` | Redis 连接池与重连 | `redis_connection*`、`redis_pool.*`、`redis_value.*`、`register_redis*` |
| `postgres/` | PostgreSQL 连接池与重连 | `pg_connection.*`、`db_pool.*`、`db_result.h`、`db_value.h`、`register_postgresql.*` |
| `nats/` | NATS 发布/订阅/请求应答 | `nats_manager*`、`register_nats.cpp` |
| `etcd/` | 服务注册与 KV、目录快照 | `etcd_manager*`、`service_registry.*`、`service_directory.*`、`slice_catalog.*`、`slice_directory.*`、`register_etcd.cpp` |

大文件按职责拆成多个 `.cpp`（同一类/同一注册入口的实现分文件），跨编译单元共享的
内部定义放在 `*_internal.h`，接口头文件与调用方不变；CMake 用 `GLOB_RECURSE CONFIGURE_DEPENDS`
自动收集新增实现文件。

Lua 侧的接口大致是 `redis.Connect/Set/AsyncCall`、`pg.AsyncConnect/AsyncQuery`、
`nats.Connect/Publish/Subscribe`、`etcd.Connect/Put`，完整列表看各 `register_*.cpp`。

## 1. 断线会自动重连

| 组件 | 初始退避 | 最大退避 | 做法 |
|---|---|---|---|
| Redis | 200 ms | 5000 ms | 指数退避 `200 << n`，`SetAutoReconnect(true)` 开启 |
| PostgreSQL | 300 ms | 5000 ms | 指数退避 `300 << n`，达到上限封顶 5s |
| NATS | 2000 ms | — | 库自带：无限重试 + 抖动（`SetMaxReconnect(-1)`、`ReconnectWait(2000)`、`ReconnectJitter(500, 2000)`） |
| ETCD | — | — | 连接失败计入 `gb_etcd_connect_failures_total`，由上层 Watch/KeepAlive 重建 |

几条行为约定：

- **主动 `Disconnect()` 不会触发重连**，只有被动掉线才重连。
- 重连有代数（`io_epoch_`）：旧连接迟到的回调不会误杀刚建好的新连接。
- 断线期间发出的 NATS 消息计入 `gb_nats_messages_dropped_total`，不会假装成功。
- 连接状态与重连次数都有指标：`gb_redis_connected`、`gb_redis_reconnect_attempts_total`、`gb_redis_reconnect_success_total`；
  PG 前缀 `gb_pg_`；NATS 为 `gb_nats_connected` / `gb_nats_disconnects_total` / `gb_nats_reconnects_total`。
  完整清单见 [可观测模块](../observability/README.md)。

## 2. 配置校验：写错就报清楚原因

C++ 侧 `LoadDbConfig` / `LoadRedisConfig`（db 服务启动时）逐项检查主机、端口、库名、超时、口令；
Lua 的 `redis.Connect` / `pg.AsyncConnect` 同样先校验再连，非法配置直接拒绝并回调错误。
口令规则见 [安全模块](../security/README.md)：PG 必须有口令，Redis 非回环必须有口令。

## 3. trace_id 在异步回调里不丢

异步调用容易丢"提交时是哪条请求"，统一用 `gb::trace::WrapCallback(fn)`：
提交时捕获当前线程的 trace_id，回调执行时还原，日志里的 `tid=` 能串起全链路。

- Redis：异步命令提交处包住 `on_reply`。
- PG：query / exec / 参数化 / 连接 / 事务等回调统一包住。
- NATS：通过消息头 `X-Trace-Id` 传递（**不改 30 字节 `Meta` 线协议**），订阅回调与请求应答在投递 Worker 时还原。

细节见 [可观测模块 trace_id 章节](../observability/README.md)。

## 4. etcd 服务注册契约（C++ 与 Go 共用）

`service_registry.*` 与 Go 的 `internal/common/etcdclient/registry.go` 写同一份 `ServiceInstance` JSON：
`service / app_type / instance / group / tcp_addr / http_addr / admin_addr / load / capacity / weight`，全部字段都写，空值不省略，双方都能解码对方的值。

- 主键 `/gb/services/<name>/<instance>` 必写；`group >= 0` 时附加 `/gb/groups/<group>/<name>/<instance>`；未分组（`group < 0`）不写组键。
- `game` 和 `gateway` 才参与分组：`group` 来自启动参数 `-g`（默认 1，scene 与 Go 服务固定 -1）；`weight` 来自 `-w`，只有 game 填（其他服务填 0），db 把在线 game 的 `weight` 按组相加实时聚合组权重；`load` 目前只有 game 上报，`capacity` 只有 game 填 `capacity_per_game`。
- 地址一律 `<advertise_ip>:<port>`，不带 scheme；`service_types.kinds` 没声明的端点写空串。
- Go 没有独立 admin 端口，`admin_addr` 与 `http_addr` 相同。
- 如果 etcd 里还看到旧的 `http://...` 字符串值，说明跑的是旧 Go 编译产物，重新 `go build` 即可。

`/gb/slices/<slice_id>` 是另一份 etcd 数据，同一族契约放在同目录：`slice_directory.*` 定义键、
`SliceRoute` JSON 值和无锁快照的纯逻辑（不碰网络、可单测），`slice_catalog.*` 负责 watch / 拉全量 /
put 的接入流程（与 `service_directory.*` 同一套做法）。归属是持久业务状态，不挂 lease；
客户端拿 game 下发的 `kcp_addr` 直连 scene 后，**scene 进程内**「片 ID → Worker」的映射是业务专属状态，
放 `cpp_services/server/scene_server/slice_worker_table.*`，不属于公共层。

## 5. 和 Go 服务怎么互通

NATS 与 HTTP 是跨语言通道；NATS 消息体前统一带 30 字节 `Meta`（Go 侧 `internal/common/protocol` 对齐）。
Go 公共层的对应实现：`internal/common/logging`（zap+lumberjack）、`internal/common/metrics`（`gb_go_*`）、
`internal/common/etcdclient`（clientv3 + lease 注册，对应这里的 `EtcdManager`）。
详见 [Go 服务架构](../../../go_services/README.md)。

## 6. 怎么验证

```bash
# 单元测试：假 Redis 服务端断线 → 指数退避重连 → Ping 恢复
build/Debug/Debug/bin/gb_tests "[unit]" --test-case "*redis*"

# Lua 集成测试（需要外部 Redis/PG/NATS/ETCD）
GB_TEST_PG_PASSWORD=... GB_TEST_REDIS_PASSWORD=... build/Debug/Debug/bin/gb_tests "[lua-integration]"
```

`tests/lua/integration/pg_test.lua` 里有 `pg_terminate_backend` 强杀连接后自动重连的用例。完整说明见 [测试手册](../../../tests/README.md)。

## 常见疑问

- **断线时业务调用会怎样？** 调用失败并回调错误；重连成功后自动恢复。NATS 断线期间的发布计入 dropped 指标。
- **能关掉重连吗？** `SetAutoReconnect(false)`；主动 `Disconnect()` 也会停掉重连调度。
- **为什么指标看不到？** 指标按首次使用出现，要有实际连接/重连事件。
- **改配置要重启吗？** 中间件地址启动时读取，要重启；Lua 脚本逻辑可以热重载，见 [Lua 与热重载](../script/README.md)。
