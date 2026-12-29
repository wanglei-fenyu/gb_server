# 可观测模块（observability）

一句话：**每个进程都有一个小型管理面 HTTP（探针 / 指标 / 改日志级别 / Lua 热重载），加上统一的日志轮转和 trace_id 串联**。

相关代码：`cpp_services/base/observability/`（`gb.base.metrics`：`metrics-core/group/service/middleware/runtime/facade.cppm`）、`cpp_services/base/trace/`（`gb.base.trace`）、`cpp_services/runtime/admin/`（`admin.cppm` + `admin-config.cpp` / `admin-server.cpp`）、`cpp_services/base/log/`（`log.cppm` + `log-*.cppm`）。
抓取与看板配置在 `deploy/prometheus/`、`deploy/grafana/`。

## 目录里有什么

模块 `gb.base.metrics` 独占本目录，文件扁平放置：主接口 `metrics.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `metrics.cppm`（主接口） | — | 进程内指标注册表、领域指标分组与运维门面 |
| `metrics-core.cppm` | `:core` | Label、Registry 与无锁快路径实现 |
| `metrics-facade.cppm` | `:facade` | Metrics 运维门面与内置指标 HELP 登记 |
| `metrics-group.cppm` | `:group` | MetricGroup 指标分组基类 |
| `metrics-middleware.cppm` | `:middleware` | Redis / PostgreSQL / MongoDB / NATS / etcd 指标 |
| `metrics-runtime.cppm` | `:runtime` | ThreadPool 与 Worker 运行指标 |
| `metrics-service.cppm` | `:service` | 连接/消息/RPC/背压/认证/游戏/网关/场景/Lua 热重载指标 |
| `metrics-core.cpp` | — | 实现单元（`module gb.base.metrics;`） |
| `metrics-facade-help.cpp` | — | 实现单元（`module gb.base.metrics;`） |
| `metrics-facade.cpp` | — | 实现单元（`module gb.base.metrics;`） |
| `metrics-runtime-worker.cpp` | — | 实现单元（`module gb.base.metrics;`） |

## 1. 管理面（admin HTTP）

端口公式 `port_bases.admin + app_type * port_stride + (实例号 - 1)`：

| 进程 | 实例 1 | 实例 2 |
|---|---|---|
| `db_server`（APP_DB=1） | 30100 | 30101 |
| `game_server`（APP_GAME=2） | 30200 | 30201 |
| `scene_server`（APP_SCENE=3） | 30300 | 30301 |
| `gateway_server`（APP_GATEWAY=4） | 30400 | 30401 |

上表是端口公式展开结果；当前 `tools/quick_start.py` 的 LAYOUT 只起 scene1（没有 scene2），
`db` 也只起 1 个实例，所以 `prometheus.yml` 中 C++ target 共 6 个。

监听地址用 `GB_BIND_IP`（常配 `0.0.0.0`，内网访问；不要直接暴露公网）。
Go 服务没有独立 admin 端口，这些端点挂在各自的业务 HTTP 端口上（18500/18600/18700）。

### 端点

| 方法与路径 | 鉴权 | 说明 |
|---|---|---|
| `GET /healthz` / `GET /livez` | 免 | 进程存活 |
| `GET /readyz` | 免 | 逐项就绪，未就绪返回 503 |
| `GET /metrics` | Bearer | Prometheus 文本（`gb_*` / `gb_go_*`，带 `# HELP` / `# TYPE`） |
| `GET /version` | Bearer | `{"app","app_type","version","build_time"}` |
| `POST /admin/log/level` | Bearer | 改运行时日志级别：`{"level":"debug"}` 或 `?level=debug`；非法级别 400 |
| `POST /admin/lua/reload` | Bearer | Lua 热重载：`{"dry_run":true}` / `{"workers":[0]}` / `{}` |
| `POST /admin/lua/rollback` | Bearer | 回滚到 last-good |
| `GET /admin/lua/status` | Bearer | 当前版本、last-good、watcher 状态 |

鉴权：`Authorization: Bearer <GB_ADMIN_TOKEN>`，常量时间比较；失败 401 + `WWW-Authenticate: Bearer`。
审计日志：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`、`[Admin] auth failed op=... path=... remote=...`。

代码入口：

```cpp
AdminServer::Instance().Start(app_name, app_type, version, build_time, ip, port, token);
AdminServer::Instance().SetCheck("server", [] { return std::make_pair(ok, detail); }); // 供 /readyz
```

`ServerApp` 启动后按 `GB_ADMIN_TOKEN` 拉起 admin，退出时 `Stop()`（幂等）。

## 2. 日志：配置化 + 按大小轮转

```yaml
log: { level: info, dir: logs, console: true, async: true, max_size_mb: 100, max_files: 10 }
```

| 属性 | 默认 | 说明 |
|---|---|---|
| `level` | `info` | `trace/debug/info/warn/warning/error/critical/off`，运行时可改 |
| `dir` | `logs` | 落盘路径 `<dir>/<服务>/<服务><实例号>_<时间戳>.log`；`GB_LOG_ROOT` 可覆盖根目录；拒绝路径穿越 |
| `console` / `async` | `true` / `true` | 控制台双写、异步刷盘 |
| `max_size_mb` / `max_files` | `100` / `10` | 单文件轮转阈值与保留份数 |

配置非法（坏 YAML、非法级别/布尔/大小、路径穿越）启动即失败，不静默降级。
Go 服务的日志规则与本模块一致（zap + lumberjack 同名路径规则），见 [Go 服务手册](../../../go_services/README.md)。

## 3. trace_id 全链路

源码 `cpp_services/base/trace/trace.*`，目标只有一个：**一次请求从入站到回调、到日志，都能用 `tid=<id>` 串起来**。

| API | 说明 |
|---|---|
| `Generate()` | 16 字节随机 → 32 位小写 hex |
| `IsValid(id)` | 长度 16..32 全十六进制 |
| `NormalizeOrGenerate(incoming)` | 合法则转小写沿用，否则重新生成 |
| `Current()/HasCurrent()/SetCurrent()/Clear()` | 线程本地上下文 |
| `ScopedTrace(id)` | RAII 作用域，支持嵌套，离开时恢复 |
| `WrapCallback(fn)` | 提交时捕获当前 trace，回调执行时还原 |

传播点：

| 边界 | 行为 |
|---|---|
| HTTP 入站 | 读 `X-Trace-Id`（大小写不敏感），合法沿用、非法忽略并重新生成；写进请求/响应头，handler 全程 `ScopedTrace` |
| HTTP 出站 | 当前线程有上下文且调用方没显式带头时自动附带 |
| Lua HTTP 桥 | 投递 Worker 的 lambda 里还原请求的 trace |
| NATS | 通过消息头 `X-Trace-Id` 传递（不改 30 字节 `Meta` 线协议）；订阅回调/请求应答在投递 Worker 时还原 |
| Redis / PG 回调 | 提交处统一 `WrapCallback`，异步回调里 `tid=` 不丢 |
| RPC 调用 | 响应/超时/取消回调由 `RpcCall` 用发起时记录的 `trace_id_` 还原（`ScopedTraceOptional`） |
| Worker 间普通消息 | 投递 `Worker::Post` 时用 `WrapCallback` 或显式捕获 `Current()` 还原 |

日志前缀：线程有 trace 上下文时，`LOG_*` 输出前自动加 `tid=<id>| `，例如
`DbServer.cpp:403|tid=aabb...| DbServer: http request POST /api/login from 127.0.0.1`；无上下文保持原格式。

> 兼容说明：`gb::Meta` 固定 30 字节，NATS 载荷与 TCP/KCP 帧前缀一致，Go 侧
> `protocol.MetaSize` 与 `tcpframe` 的 `meta_size` 校验都是 30；自定义 TCP/KCP 帧不传播
> 帧内 trace，跨服务排障依靠 HTTP/NATS 的 `X-Trace-Id` 与日志 `tid=` 前缀。

## 4. 指标

### 分层结构

```
业务/框架代码  ──► 指标分组类（metric_*.h，每个类负责一类指标）
                        │  指标名 + # HELP + 语义化方法，全部集中在一处
                        ▼
                  metrics::Registry（metrics.h/.cpp，只管计数/ gauge / 直方图与 Prometheus 渲染）
                        │
                        ▼
                  AdminServer /metrics（只调 Metrics::Instance().Render()）
```

- `metrics.*`：**底层存储**，线程安全的 `Registry`（按指标名哈希分 16 片、每片独立锁，高频埋点不争全局锁），
  支持 Counter / Gauge / Histogram 与标签 `Label{key,value}`；
  标签值转义 `\` / `"` / 换行；Histogram 固定桶（1ms..10s + `+Inf`，输出 `_bucket` / `_sum` / `_count`）。
  `Render()` 逐片取快照后按指标名排序输出，渲染期间不持锁。业务逻辑不直接调用它。
- `metric_group.h`：`MetricGroup` 基类，持有 `Registry&`（默认全局单例，单测可注入独立实例），
  提供 `Help()` 登记 `# HELP`。所有分组的记录方法都是 `const`（无状态视图）。
- `metric_*.h`：按指标域拆分的**小类**，每个类独占自己的指标名与 `# HELP` 文本：

| 类 | 使用方式 | 覆盖指标 |
|---|---|---|
| `ConnectionMetrics` | 门面单例 | `gb_connections_*` |
| `MessageMetrics` | 门面单例 | `gb_messages_*` |
| `RpcMetrics` | 门面单例 | `gb_rpc_*` |
| `BackpressureMetrics` | 门面单例 | `gb_backpressure_*` |
| `RedisMetrics` / `PgMetrics` / `NatsMetrics` / `EtcdMetrics` | 门面单例 | `gb_redis_*` / `gb_pg_*` / `gb_nats_*` / `gb_etcd_*` |
| `LuaReloadMetrics` | 门面单例 | `gb_lua_*` |
| `AuthMetrics` | `DbServer` 实例 → 注入 `AuthService` | `gb_auth_*` |
| `GameMetrics` | `GameTcpHandlers` 实例成员 | `gb_game_*` |
| `GatewayMetrics` | `GatewayHandlers` 实例成员 | `gb_gateway_*` |
| `SceneMetrics` | `SceneWorkerLogic` / `SceneHandlers` 实例成员 | `gb_scene_*` |
| `WorkerMetrics` | 每个 `Worker` 一个实例（`metric_worker.cpp`） | `gb_worker_*`（含 1s 窗口与平台 CPU 时间） |
| `ThreadPoolMetrics` | `ThreadPool` 实例成员（默认全局 `Registry`，单测可注入） | `gb_thread_pool_*`（启用态/线程数/积压/任务计数/耗时） |

- `metrics-facade.cppm` / `metrics-facade.cpp` / `metrics-facade-help.cpp`：`Metrics` 门面单例，聚合基础设施分组，负责 `gb_uptime_seconds` / `gb_build_info` 与统一 `Render()`；
  `AdminServer::Start` 调 `SetBuildInfo()`，`HandleMetrics` 只调 `Render()`。
- `metric_help.cpp`：`RegisterBuiltinHelp()` 保留为兼容入口，委托给门面。

接入示例：

```cpp
// 基础设施：使用门面单例
gb::metrics::Metrics::Instance().Messages().OnReceived(meta_size, data_size);

// 业务处理器：对象内持有实例（构造时可注入隔离 Registry 做单测）
class GameTcpHandlers {
    gb::metrics::GameMetrics metrics_;
};
metrics_.OnClientMessageDropped("blacklisted");
```

新增指标只需在对应分组类里加一个 `static constexpr` 名称/HELP 与语义化方法，业务逻辑不出现裸指标字符串。

| 分类 | 指标 |
|---|---|
| 内置 | `gb_uptime_seconds`、`gb_build_info{app,version}` |
| 认证 | `gb_auth_login_success_total`、`gb_auth_login_failed_total`、`gb_auth_register_total`、`gb_auth_session_issued_total`、`gb_auth_rate_limited_total` |
| TCP 连接 | `gb_connections_total`、`gb_connections_current` |
| 消息 | `gb_messages_received_total`、`gb_messages_bytes_received_total`、`gb_messages_sent_total`、`gb_messages_bytes_sent_total`、`gb_messages_send_failed_total` |
| 丢弃 | `gb_messages_dropped_total{reason}`（`invalid_meta / no_worker / no_handler / no_rpc_handler / unknown_worker`） |
| RPC | `gb_rpc_calls_total`、`gb_rpc_completed_total`、`gb_rpc_timeout_total`、`gb_rpc_cancelled_total`、`gb_rpc_failed_total`、`gb_rpc_duration_seconds` |
| Worker/背压 | `gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`（**1=过载，0=正常**）、`gb_worker_pending_rpcs{worker}`、`gb_worker_cpu_percent{worker}`、`gb_worker_tasks_per_second{worker}`、`gb_worker_frame_avg_ms{worker}`、`gb_worker_frame_max_ms{worker}`（后四项每 1s 窗口汇总）、`gb_backpressure_paused_sessions` |
| 抢占式线程池 | `gb_thread_pool_enabled`（1=启用/0=未启用或已停止）、`gb_thread_pool_threads`、`gb_thread_pool_pending_tasks`、`gb_thread_pool_tasks_submitted_total`、`gb_thread_pool_tasks_executed_total`、`gb_thread_pool_tasks_discarded_total`、`gb_thread_pool_task_duration_seconds`（直方图）；按 `thread_pool.<服务名>` 配置，某服务未配置/0 时该进程也会登记前三项为 0，用 `gb_build_info{app="..."}` 区分服务；Grafana《gb_server 运行总览》末行「抢占式线程池」有对应面板（见 [Prometheus 说明第 7.3 节](../../../deploy/prometheus/README.md#73-预置看板结构)） |
| Redis / PG | `gb_redis_connected`、`gb_redis_reconnect_attempts_total`、`gb_redis_reconnect_success_total`；`gb_pg_connected`、`gb_pg_reconnect_attempts_total`、`gb_pg_reconnect_success_total` |
| NATS | `gb_nats_connected`、`gb_nats_disconnects_total`、`gb_nats_reconnects_total`、`gb_nats_messages_published_total`、`gb_nats_messages_dropped_total{reason}`、`gb_nats_shard_dispatch_skipped_total{reason}` |
| ETCD | `gb_etcd_connected`、`gb_etcd_connect_failures_total` |
| Lua | `gb_lua_reload_total{result}`（`ok` / `fail`）、`gb_lua_version_info{worker,version}` |
| game 业务 | `gb_game_client_msg_total`、`gb_game_client_msg_dropped_total`、`gb_game_player_offline_total{result}`、`gb_game_enter_scene_total{result}`、`gb_game_player_data_get_total{result}`、`gb_game_player_data_set_total{result}` |
| gateway 业务 | `gb_gateway_ping_total`、`gb_gateway_echo_total`、`gb_gateway_forward_total`、`gb_gateway_msg_dropped_total`、`gb_gateway_offline_notify_total{target,result}` |
| scene 业务 | `gb_scene_instances`、`gb_scene_players`、`gb_scene_enter_total`、`gb_scene_leave_total`、`gb_scene_action_total`、`gb_scene_enter_forward_total`、`gb_scene_msg_dropped_total{reason}`、`gb_scene_offline_removed_total`、`gb_scene_offline_ignored_total`、`gb_scene_ping_total`、`gb_scene_heartbeat_timeout_total{reason}` |

指标按首次使用才出现：刚启动没流量时 `/metrics` 里只有内置指标，跑一次请求再看。
直接核对：

```bash
curl -s -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/metrics | grep -E '^gb_' | head
```

## 5. Prometheus / Grafana

- 抓取：`deploy/prometheus/prometheus.yml`，两个 job——
  `gb_server`（C++，共 6 个 target：db 30100；game 30200/30201；scene 30300；gateway 30400/30401，带 `app` 和 `instance_name` 标签）
  和 `gb_go`（Go，18500/18600/18700，共 3 个），合计 9 个 target，与 `tools/quick_start.py` 的 LAYOUT 一致（scene 只有 1 个实例）。
  只跑单实例时删掉 game2/gateway2 的 target，避免误报 `TargetDown`。
- 鉴权：Prometheus 用 `bearer_token_file: /etc/prometheus/secrets/admin_token`，文件内容必须等于 `GB_ADMIN_TOKEN`，
  权限 `644`（容器内 Prometheus 以 `nobody` 运行，`600` 会 `permission denied`）。
- 告警：`deploy/prometheus/alert_rules.yml`（20 条：C++ 侧覆盖 `TargetDown`、认证异常、依赖断连/重连风暴、Worker 过载/背压、消息丢弃与 RPC 错误；Go 侧 `GbGoTargetDown`、5xx、NATS/etcd 异常）。
- Grafana：`deploy/grafana/docker-compose.yml` 一键起 Prometheus（9091，避开常被 Clash/mihomo 占用的 9090）+ Grafana（默认 3300，
  可用 `GB_GRAFANA_PORT` 覆盖），自动挂好数据源 `gb-prometheus` 和看板《gb_server 运行总览》《Go 服务运行总览》。
- 上线步骤与验收命令：[监控栈上线清单](../../../deploy/MONITORING_CHECKLIST.md)；
  细节：[Prometheus 说明](../../../deploy/prometheus/README.md)、[Grafana 说明](../../../deploy/grafana/README.md)。

## 6. 相关测试

| 文件 | 覆盖 |
|---|---|
| `tests/unit/observability/admin_server_test.cpp` | 真实回环 HTTP：探针 200/503、Bearer 401、`/metrics`、`/version`、`/admin/log/level`、404 |
| `tests/unit/observability/admin_config_test.cpp` | admin 配置加载、token 校验 |
| `tests/unit/observability/metrics_test.cpp` | Counter/Gauge/Histogram、标签与转义、HELP、类型冲突、并发 |
| `tests/unit/observability/metric_groups_test.cpp` | 指标分组类的指标名、标签、`# HELP` 契约（注入独立 `Registry` 隔离）；分片注册表并发写入与渲染 |
| `tests/unit/observability/metrics_instrumentation_test.cpp` | 回环 TCP 的连接/消息/字节计数、断链回落、RPC 失败、NATS 丢弃 |
| `tests/unit/observability/trace_test.cpp` | trace 生成/校验/归一化、`ScopedTrace` 嵌套、`WrapCallback`、`LOG_*` 前缀、HTTP 头透传 |
| `tests/unit/log/log_config_test.cpp` | 日志级别解析、`log:` 段与非法配置、路径规则、运行时改级别 |
