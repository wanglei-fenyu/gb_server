# 可观测模块（observability）

包含三块：**管理面（admin HTTP）**、**日志配置化与链路追踪（trace_id）**、**指标与告警**。
源码在 `src/observability/`、`src/log/`；抓取配置在 `deploy/prometheus/`。

## 1. Admin 管理面

每个进程独立监听 `GB_BIND_IP`（默认 0.0.0.0；端口 = `port_bases.admin + app_type * port_stride + (实例号 - 1)`，每类从 1 开始；
token 由 `admin.token: "${GB_ADMIN_TOKEN}"` 从 `.env` 注入）：

| 进程 | admin 端口（instance_id=1） |
|---|---|
| `db_server` (`APP_DB=1`) | 30100 |
| `game_server` (`APP_GAME=2`) | 30200 |
| `scene_server` (`APP_SCENE=3`) | 30300 |
| `gateway_server` (`APP_GATEWAY=4`) | 30400 |

### 端点

| 方法与路径 | 鉴权 | 说明 |
|---|---|---|
| `GET /healthz` | 免鉴权 | 进程存活：`{"status":"ok"}` |
| `GET /livez` | 免鉴权 | 存活探针（同上） |
| `GET /readyz` | 免鉴权 | 逐项就绪：`{"status":"ready|not_ready","app":"...","checks":[{"name":"server","ok":true,"detail":"..."}]}`，未就绪返回 `503` |
| `GET /metrics` | Bearer | Prometheus 文本（内置 `gb_uptime_seconds`、`gb_build_info{app,version}` + 自定义 `gb_*` 指标，带 `# HELP` / `# TYPE`） |
| `GET /version` | Bearer | `{"app","app_type","version","build_time"}`（`version` 来自编译宏 `GB_GIT_SHA`） |
| `POST /admin/log/level` | Bearer | 修改运行时日志级别：JSON `{"level":"debug"}` 或 `?level=debug`，返回 `{"level":"debug"}`；非法级别 400 |
| `POST /admin/lua/reload` | Bearer | Lua 热重载：`{"dry_run":true}` / `{"workers":[0]}` / `{}`；返回 `{"ok","dry_run","from","to","error","workers":[{"worker","ok","error"}]}` |
| `POST /admin/lua/rollback` | Bearer | Lua 回滚到 last-good，参数同 reload（`workers` 可选） |
| `GET /admin/lua/status` | Bearer | `{"current","last_good","watch","last_action","last_result","last_time"}` |
| 其它 | — | `404` |

鉴权：`Authorization: Bearer <GB_ADMIN_TOKEN>`，常量时间比较；失败返回 `401` + `WWW-Authenticate: Bearer`。
审计日志：`[Admin] op=<op> remote=<ip> result=ok|fail|bad_request ...`、`[Admin] auth failed op=... path=... remote=...`。

### 代码入口（`src/observability/admin_server.h`）

```cpp
AdminServer::Instance().Start(app_name, app_type, version, build_time, ip, port, token);
AdminServer::Instance().SetCheck("server", [] { return std::make_pair(ok, detail); }); // 供 /readyz
```

`ServerApp` 在启动后按配置加载并启动 admin；`Stop()` 投递到自身 io_context 后 join，幂等。

## 2. 日志配置化与轮转

源码 `src/log/log_config.*`、`src/log/log.*`、`src/app/app.*`。

```xml
<log level="info" dir="log4" console="true" async="true" max_size_mb="100" max_files="10"/>
```

| 属性 | 默认 | 说明 |
|---|---|---|
| `level` | `info` | `trace/debug/info/warn/warning/error/critical/off`（忽略大小写） |
| `dir` / `file` | `log4` / `<app>.log` | 按 `APP_TYPE` 命名：`login.log`/`gateway.log`/`game.log`/`db.log`；支持 `dir`、`file` 属性（或旧式单属性），拒绝路径穿越 |
| `console` | `true` | 是否同时输出到控制台 |
| `async` | `true` | 异步 logger |
| `max_size_mb` | `100` | 单文件轮转大小 |
| `max_files` | `10` | 保留文件份数 |

- `GbLog::Init(const GbLogOptions&)` 用 `rotating_file_sink` 轮转并自动创建目录；旧 `Init` 签名保留并委托。
- 配置非法（坏 XML、非法级别/布尔/大小、路径穿越）记录 `log_cfg_error_`，`ServerApp::OnInit` fail-fast。
- 运行时级别：`gb::logcfg::SetRuntimeLevel`（admin 接口调用）。

## 3. trace_id 全链路

源码 `src/observability/trace.{h,cpp}`。

### 3.1 核心 API

| 函数/类型 | 说明 |
|---|---|
| `Generate()` | 16 字节随机数 → 32 位小写 hex |
| `IsValid(id)` | 长度 16..32，全十六进制（大小写均可） |
| `NormalizeOrGenerate(incoming)` | 合法则转小写返回；空/过短/过长/非 hex/含 CRLF 或空格则重新生成 |
| `Current()/HasCurrent()/SetCurrent()/Clear()` | 线程本地上下文 |
| `ScopedTrace id(id)` | RAII 作用域，析构恢复进入前的值（支持嵌套） |
| `WrapCallback(fn)` | 提交线程捕获当前 trace_id，回调执行时还原；空 `std::function` 原样返回 |

常量：`gb::trace::kTraceIdLength = 32`、`gb::trace::kHeaderName = "X-Trace-Id"`。

### 3.2 传播路径与插入点

| 边界 | 位置 | 行为 |
|---|---|---|
| HTTP 入站 | `src/network/http/server_http.hpp` | 读 `X-Trace-Id`（头名大小写不敏感），合法归一化沿用、非法忽略并重新生成；写入 `Request/Response` 并建 `ScopedTrace` 覆盖整个 handler |
| HTTP 出站 | `src/network/http/client_http.hpp` | 调用方未显式带 `X-Trace-Id` 且当前线程有上下文时自动附带 |
| HTTP 响应 | `server_http.hpp::Response::write_header` | 自动回写 `X-Trace-Id`（handler 已显式设置时不重复写） |
| Lua HTTP 桥 | `src/network/http/register_http.h` | 投递到 Worker 的 lambda 内用请求 trace_id 建 `ScopedTrace` |
| NATS 发布 | `src/middleware/nats/nats_manager.cpp::detail::PublishMessage` | 有上下文时写消息头 `X-Trace-Id`（不改 30 字节 `Meta` 线协议）；无上下文走零开销原路径 |
| NATS 订阅/收件箱 | `nats_manager.cpp` | `ExtractTraceId` 取头（销毁消息前），投递 Worker 的 lambda 开头还原上下文 |
| Redis 回调 | `src/middleware/redis/redis_connection.cpp` | 异步命令提交处 `WrapCallback(on_reply)` |
| PG 回调 | `src/middleware/postgres/pg_connection.cpp` | 异步查询/连接/事务 8 处回调统一 `WrapCallback` |

### 3.3 日志前缀

`src/log/log.h`：所有 `LOG_*` 宏经 `gb::log_detail::LogCall` 输出；当前线程存在 trace 上下文时，
消息前加 `tid=<id>| ` 前缀（前缀在调用线程拼好，异步 logger 不会串 trace）；无上下文保持原格式。
HTTP 请求日志示例：`DbServer.cpp:403|tid=aabb...| DbServer: http request POST /api/login from 127.0.0.1`。

> 当前未覆盖：自定义 KCP/TCP 帧、RPC（msgpack/protobuf 调用）、Worker 间普通消息投递。
> 若原生 TCP 链路也需要串 trace，需在 `message_meta.h` 或 RPC 头中扩展字段。

## 4. 指标

### 4.1 指标库（`src/observability/metrics.{h,cpp}`、`metric_help.*`）

- `Registry::Instance()` 全局单例，线程安全；支持 Counter / Gauge / Histogram，可选标签 `Label{key,value}`：
  `Inc(name, labels, v)`、`SetGauge(name, labels, v)`、`Observe(name, labels, v)`，旧无标签 API 保持兼容。
- 标签值转义 `\` / `"` / 换行；空 key 忽略；同一指标名跨类型写入忽略；`Reset()` 清观测保留 HELP。
- Histogram 固定桶：1ms、2ms、5ms、10ms、25ms、50ms、100ms、250ms、500ms、1s、2.5s、5s、10s + `+Inf`；
  输出 `_bucket{le}`、`_sum`、`_count`。`gb_rpc_duration_seconds` 仅统计成功完成的调用。
- `metric_help.cpp::RegisterBuiltinHelp()` 集中登记全部 `gb_*` 的 `# HELP`，`/metrics` 渲染前幂等调用。

### 4.2 指标清单

| 分类 | 指标 | 类型 / 标签 | 说明 |
|---|---|---|---|
| 内置 | `gb_uptime_seconds`、`gb_build_info{app,version}` | gauge | 进程运行时长、构建信息 |
| 认证 | `gb_auth_login_success_total`、`gb_auth_login_failed_total`、`gb_auth_register_total`、`gb_auth_session_issued_total`、`gb_auth_rate_limited_total` | counter | db_server 认证行为（见 [security](../security/README.md)） |
| TCP 连接 | `gb_connections_total`、`gb_connections_current` | counter / gauge | `OnAccepted` 累加；关闭/清理时按当前会话数回调 |
| 消息 | `gb_messages_received_total`、`gb_messages_bytes_received_total`、`gb_messages_sent_total`、`gb_messages_bytes_sent_total`、`gb_messages_send_failed_total` | counter | 收发计数在传输层 `ServerImpl::OnReceived` / `Session::on_sent/on_send_failed` |
| 丢弃 | `gb_messages_dropped_total{reason}` | counter | `reason`：`invalid_meta`、`no_handler`、`no_rpc_handler`、`unknown_worker` |
| RPC | `gb_rpc_calls_total`、`gb_rpc_completed_total`、`gb_rpc_timeout_total`、`gb_rpc_cancelled_total`、`gb_rpc_failed_total` | counter | `calls` 在发起后、`failed` 在无 session/timer 等发送前失败 |
| RPC 耗时 | `gb_rpc_duration_seconds` | histogram | 完成调用往返耗时 |
| Worker/背压 | `gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`、`gb_worker_pending_rpcs{worker}`、`gb_backpressure_paused_sessions` | gauge | `ProcessFrame` 每帧采样（worker 标签缓存避免每帧分配）；背压暂停会话数 |
| Redis | `gb_redis_connected`、`gb_redis_reconnect_attempts_total`、`gb_redis_reconnect_success_total` | gauge / counter | 进程内连接计数与重连计数 |
| PG | `gb_pg_connected`、`gb_pg_reconnect_attempts_total`、`gb_pg_reconnect_success_total` | gauge / counter | 同上 |
| NATS | `gb_nats_connected`、`gb_nats_disconnects_total`、`gb_nats_reconnects_total`、`gb_nats_messages_published_total`、`gb_nats_messages_dropped_total` | gauge / counter | 未连接时发布/请求计入 dropped |
| ETCD | `gb_etcd_connected`、`gb_etcd_connect_failures_total` | gauge / counter | 连接状态与失败次数 |
| Lua | `gb_lua_reload_total{result}`、`gb_lua_version_info{worker,version}` | counter / gauge | 热重载结果与各 Worker 当前版本（1 表示生效） |

> 指标按首次使用出现：进程启动后需要有对应流量/事件才会看到。`/metrics` 输出 `# HELP`/`# TYPE`。

### 4.3 实机核对方法

```bash
curl -s -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/metrics | grep -E "^# (HELP|TYPE) gb_|^gb_"
```

已实测出现：`gb_pg_connected 1`、`gb_redis_connected 2`（pool_size=2）、`gb_worker_*{worker="0"/"1"}`、
TCP 建连后 `gb_connections_total 1`、发送未注册 type 帧后 `gb_messages_received_total 1`、
`gb_messages_bytes_received_total 30`、`gb_messages_dropped_total{reason="no_handler"} 1`。

## 5. Prometheus 抓取与告警

- 配置：`deploy/prometheus/prometheus.yml`（job `gb_server`，4 targets `127.0.0.1:30100/30200/30300/30400`（db/game/scene/gateway），带 `app` 标签，`bearer_token_file: /etc/prometheus/secrets/admin_token`，15s）、`alert_rules.yml`（`TargetDown` 1m critical；`LoginFailedBurst` 5m > 100；`RateLimitBurst` 5m > 20）。
- Go 服务对应 job `gb_go`（3 targets `18500/18600/18700`，login/mail/chat），指标统一 `gb_go_*` 前缀
  （`go_services/internal/common/metrics`），告警 `GbGoTargetDown` / `GbGoHttp5xxBurst` /
  `GbGoNatsDisconnected` / `GbGoEtcdConnectFailures`，看板 `deploy/grafana/dashboards/gb_go_services.json`；
  `/metrics` 与 `/admin/log/level` 同样用 `admin.token` 做 Bearer 鉴权。
- 部署步骤、Docker host 网络运行、`promtool` 校验与排查见 [Prometheus 部署说明](../../deploy/prometheus/README.md)。
- Grafana 看板接入（预置 compose / 数据源 / 看板 JSON、面板 PromQL、告警联动与排障）见 [Prometheus 说明](../../deploy/prometheus/README.md) 第 7 节与 [Grafana 资源说明](../../deploy/grafana/README.md)。
- `deploy/prometheus/secrets/` 已被 `.gitignore` 忽略，禁止提交真实 token。

## 6. 测试与验证

| 文件 | 覆盖 |
|---|---|
| `tests/unit/admin_server_test.cpp` | 真实回环 HTTP：探针 200/503、Bearer 401、`/metrics` 文本、`/version`、`/admin/log/level`（JSON/query/400）、404、Stop 幂等 |
| `tests/unit/metrics_test.cpp` | Counter/Gauge/Histogram、标签隔离与转义、HELP、类型冲突、`Reset`、并发递增 |
| `tests/unit/metrics_instrumentation_test.cpp` | LoopbackServer 连接/消息/字节计数与断链回落；`RpcCall` 无会话失败；NATS 未连接发布 dropped |
| `tests/unit/trace_test.cpp` | trace 生成/校验/归一化、`ScopedTrace` 嵌套、`WrapCallback` 线程还原、`LOG_*` 前缀、回环 HTTP 头继承/生成/非法忽略/Client 自动附带 |
| `tests/unit/log_config_test.cpp` | 级别解析、`<log>` 属性与非法配置、运行时改级别 |
| `tests/unit/admin_config_test.cpp` | admin 配置加载与 token 校验 |

实机冒烟：`X-Trace-Id: AABB...` 登录响应头归一化为小写并回写，日志出现 `tid=aabb...|`；无头请求自动生成 32 位 hex；
`/metrics` 包含 `# HELP`/`# TYPE` 与上节列出的指标。
