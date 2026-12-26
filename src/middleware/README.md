# 中间件模块（middleware）

一句话：**这里是服务器连接外部存储与消息总线的地方**，包括 Redis、PostgreSQL、NATS、ETCD 四种客户端，
每个都有「C++ 实现」和「Lua 绑定」两层。业务代码（含 Lua 脚本）不直接碰第三方库，统一通过这里的接口。

## 目录里有什么

| 子目录 | 作用 | 主要文件 |
|---|---|---|
| `redis/` | Redis 异步连接池 | `redis_connection.*`（单连接与重连）、`redis_pool.*`（池）、`redis_value.*`（返回值封装）、`register_redis.cpp`（Lua 绑定） |
| `postgres/` | PostgreSQL 异步连接 | `pg_connection.*`（单连接与重连）、`db_pool.*`、`db_result.h` / `db_value.h`（结果集）、`register_postgresql.*`（Lua 绑定） |
| `nats/` | NATS 消息总线 | `nats_manager.*`（连接、发布、订阅、请求应答）、`register_nats.cpp`（Lua 绑定） |
| `etcd/` | ETCD 服务发现 / KV | `etcd_manager.*`、`register_etcd.cpp`（Lua 绑定） |

Lua 能用的接口大致是 `redis.Connect` / `redis.Set` / `redis.AsyncCall`、`pg.AsyncConnect` / `pg.AsyncQuery`、
`nats.Connect` / `nats.Publish` / `nats.Subscribe`、`etcd.Connect` / `etcd.Put` 等，详见各 `register_*.cpp`。

## 1. 断线自动重连（最重要的能力）

以前网络一抖，连接就永久失效，必须重启进程。现在四种中间件都会自动恢复：

| 组件 | 初始退避 | 最大退避 | 策略 |
|---|---|---|---|
| Redis | 200 ms | 5000 ms | 指数退避（`200 << n`，封顶 5s）；`SetAutoReconnect(true)` 开启 |
| PostgreSQL | 300 ms | 5000 ms | 指数退避（`300 << n`，封顶 5s）；`SetAutoReconnect(true)` 开启 |
| NATS | 2000 ms | — | 库自带：`SetMaxReconnect(-1)` 无限重试，`SetReconnectWait(2000)`，`SetReconnectJitter(500, 2000)` |
| ETCD | — | — | 连接失败计数 `gb_etcd_connect_failures_total`，由上层 Watch/KeepAlive 重建 |

几个容易踩的点（都已修好）：

- 主动 `Disconnect()` 是"我真的要关"，**不会**触发重连；只有被动掉线才重连。
- Redis 非阻塞 connect 阶段的 `WSAENOTCONN` 不再误判为掉线。
- 用 `io_epoch_` 区分"旧连接的过期回调"和"新连接的回调"，避免过期回调把刚建好的连接杀掉。
- `redisAsyncFree` 之后不再访问悬空指针，统一走 `DisconnectInternal` 再调度重连。
- 断线期间发出的 NATS 消息计入 `gb_nats_messages_dropped_total`，不会假装成功。

连接状态与重连次数都有指标：`gb_redis_connected`、`gb_redis_reconnect_attempts_total`、
`gb_redis_reconnect_success_total`，PG 同理（前缀 `gb_pg_`），NATS 为 `gb_nats_connected` /
`gb_nats_disconnects_total` / `gb_nats_reconnects_total`。指标清单见 [可观测模块](../observability/README.md)。

## 2. 配置校验（写错配置时给出明确原因）

`DbServer::LoadDbConfig` / `LoadRedisConfig` 已改成带校验的 bool 版本，逐项检查端口、主机、库名、
超时、口令；Lua 绑定 `redis.Connect` / `pg.AsyncConnect` 同样先解析校验，**非法配置直接拒绝发起连接并回调错误**，
不会带着半个配置去连。

口令规则见 [安全模块](../security/README.md)：必须用 `env:` / `file:` 注入，PG 必填口令，
Redis 非回环地址必填口令，admin token 至少 16 字符。

## 3. 启动失败不再崩溃

`App::Init()` 里如果 `OnInit` 失败或信号初始化失败，以前直接 `return -1`，此时线程池和 Worker 线程还在
访问已析构的静态对象，导致段错误（退出码 139）。现在按逆序 `Cleanup` 后返回 `-1`，各 `main` 检查
`app.Init() != 0` 后打印错误并以退出码 `1` 结束。实测 gateway/login/db 都能在 0.01~1.5 秒内干净退出。

## 4. trace_id 回调传播

异步调用最麻烦的是"提交请求时的链路 ID，回调时丢了"。这里统一用 `gb::trace::WrapCallback(fn)`：
提交时捕获当前线程的 trace_id，回调执行时还原，所以日志里的 `tid=` 能串起整条链路。

- Redis：`redis_connection.cpp` 异步命令提交处包裹 `on_reply`；
- PG：`pg_connection.cpp` 的 query / exec / 参数化 / 连接 / 事务共 8 处回调统一包裹；
- NATS：`nats_manager.cpp` 通过消息头 `X-Trace-Id` 传递（**不改 30 字节 Meta 线协议**），
  订阅回调与请求应答收件箱回调在投递到 Worker 的 lambda 内还原上下文。

详见 [可观测模块 trace_id 章节](../observability/README.md)。

## 5. 与 Go 服务通信

NATS 与 HTTP 是跨语言通道。Go 侧服务在 `go_services/`，线协议对齐 30 字节 `Meta`
（NATS 消息头放 trace_id，不改 Meta）。Go 公共层也提供与这里对应的能力：
`internal/common/logging`（zap+lumberjack）、`internal/common/metrics`（`gb_go_*` 指标）、
`internal/common/etcdclient`（clientv3 + lease 注册，对应 C++ `EtcdManager`；
`registry.go` 的 `ServiceInstance` 与 `service_registry.h` 的 `GbServiceInstance` 共用同一份 etcd 注册 JSON 契约），
通过 `module.Deps` 注入业务模块。参见 [Go 服务架构](../../go_services/README.md)。

## 6. 怎么验证这些能力

```bash
# 单元测试：假 Redis 服务端断线 → 指数退避重连 → Ping 恢复
./gb_tests.exe "[unit]" --test-case "*redis*"

# Lua 集成测试（需要外部 Redis/PG/NATS/ETCD）
GB_TEST_PG_PASSWORD=... GB_TEST_REDIS_PASSWORD=... ./gb_tests.exe "[lua-integration]"
```

`tests/lua/integration/pg_test.lua` 里有用 `pg_terminate_backend` 强杀连接后自动重连并继续查询的用例。
完整测试说明见 [测试手册](../../tests/README.md)。

## 常见疑问

- **连接断了业务会报错吗？** 断线期间的调用会失败并回调错误，重连成功后自动恢复；NATS 断线期发布计入 dropped 指标。
- **能不能关掉自动重连？** 可以，`SetAutoReconnect(false)`；主动 `Disconnect()` 也会停止重连调度。
- **为什么指标看不到？** 指标按首次使用出现，要有实际连接/重连事件才会注册。
- **改了配置要重启吗？** 中间件地址在启动阶段读取，需要重启；但 Lua 脚本逻辑可以热重载，见 [Lua 与热重载](../script/README.md)。
