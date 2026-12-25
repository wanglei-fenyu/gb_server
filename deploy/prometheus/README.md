# gb_server Prometheus 监控接入

> 📖 项目手册总索引：[docs/README.md](../../docs/README.md)；运维专题见 [operations](../../docs/operations/README.md)。

本目录提供 Prometheus 抓取配置与告警规则示例，接入对象是每个进程内置的 admin HTTP 服务（监听 `GB_BIND_IP`，默认 `0.0.0.0`）。

## 1. 端口与端点

| 进程 | admin 端口（instance_id=1） | 说明 |
|---|---|---|
| `db_server` (APP_DB_MGR) | 30000 | `port_bases.admin + type_slot(1)*port_stride + (实例号 - 1)` |
| `login_server` | 30300 | 同上，`type_slot(8)=3` |
| `scene_server` (APP_SPACE) | 30500 | 同上，`type_slot(32)=5` |
| `gateway_server` | 30700 | 同上，`type_slot(128)=7` |

- 免鉴权：`GET /healthz`、`GET /livez`、`GET /readyz`
- Bearer token：`GET /metrics`、`GET /version`、`POST /admin/log/level`
- 当前导出的自定义指标（启动后按需出现，均带 `# HELP` 说明）：
  - 内置：`gb_uptime_seconds`、`gb_build_info{app,version}`
  - db_server 认证：`gb_auth_login_success_total`、`gb_auth_login_failed_total`、
    `gb_auth_register_total`、`gb_auth_session_issued_total`、`gb_auth_rate_limited_total`
  - TCP 连接与消息：`gb_connections_total`、`gb_connections_current`、`gb_messages_received_total`、
    `gb_messages_sent_total`、`gb_messages_send_failed_total`、`gb_messages_bytes_received_total`、
    `gb_messages_bytes_sent_total`、`gb_messages_dropped_total{reason}`
  - RPC：`gb_rpc_calls_total`、`gb_rpc_completed_total`、`gb_rpc_timeout_total`、
    `gb_rpc_cancelled_total`、`gb_rpc_failed_total`、`gb_rpc_duration_seconds`（直方图，桶 1ms..10s）
  - Worker 队列与背压：`gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`、
    `gb_worker_pending_rpcs{worker}`、`gb_backpressure_paused_sessions`
  - 中间件连接与重连：`gb_redis_connected`、`gb_redis_reconnect_attempts_total`、
    `gb_redis_reconnect_success_total`、`gb_pg_connected`、`gb_pg_reconnect_attempts_total`、
    `gb_pg_reconnect_success_total`、`gb_nats_connected`、`gb_nats_disconnects_total`、
    `gb_nats_reconnects_total`、`gb_nats_messages_published_total`、`gb_nats_messages_dropped_total`、
    `gb_etcd_connected`、`gb_etcd_connect_failures_total`

## 2. 配置 token 文件

`/metrics` 需要 Bearer token，值与进程启动时的 `GB_ADMIN_TOKEN` 相同（至少 16 字符）：

```bash
sudo mkdir -p /etc/prometheus/secrets
printf '%s' "$GB_ADMIN_TOKEN" | sudo tee /etc/prometheus/secrets/admin_token >/dev/null
sudo chmod 600 /etc/prometheus/secrets/admin_token
```

`secrets/` 已被 `.gitignore` 忽略，禁止把真实 token 提交进仓库。

## 3. 启动 Prometheus

网络要求：admin 监听 `GB_BIND_IP`（默认 `0.0.0.0`，包含回环），Prometheus 可通过回环地址访问（`0.0.0.0` 包含 `127.0.0.1`）。

- 宿主机直接运行：把 `prometheus.yml` 中 `bearer_token_file`、`rule_files` 改为实际绝对路径即可。
- Docker 运行（Linux，使用 host 网络才能访问 `127.0.0.1`）：

```bash
docker run -d --name gb-prometheus --network host \
  -v $PWD/deploy/prometheus/prometheus.yml:/etc/prometheus/prometheus.yml:ro \
  -v $PWD/deploy/prometheus/alert_rules.yml:/etc/prometheus/alert_rules.yml:ro \
  -v /etc/prometheus/secrets/admin_token:/etc/prometheus/secrets/admin_token:ro \
  -v gb-prometheus-data:/prometheus \
  prom/prometheus:v2.53.0 \
  --config.file=/etc/prometheus/prometheus.yml \
  --storage.tsdb.path=/prometheus
```

若 Prometheus 部署在其他主机，需要通过反向代理 / 隧道把各进程 admin 端口暴露给 Prometheus（并自行保证鉴权与访问控制），然后修改 `static_configs.targets`。

## 4. 校验配置

```bash
promtool check config deploy/prometheus/prometheus.yml
promtool check rules deploy/prometheus/alert_rules.yml
```

启动后访问 `http://127.0.0.1:9090/targets`，应看到 `gb_server` 任务下 4 个 target 均为 `UP`；在 `http://127.0.0.1:9090/graph` 查询 `up{job="gb_server"}` 可验证。

## 5. 告警规则

`alert_rules.yml` 内置三条规则：

| 告警 | 条件 | 含义 |
|---|---|---|
| `GbServerTargetDown` | `up{job="gb_server"} == 0` 持续 1m | 进程退出 / admin 不可达 / token 不一致 |
| `GbServerLoginFailedBurst` | 5 分钟登录失败 > 100 | 撞库或暴力破解 |
| `GbServerRateLimitBurst` | 5 分钟触发限流 > 20 | 限流频繁触发 |

告警通知需自行接入 Alertmanager（`gb_server` 的进程内置指标不包含主机资源指标，建议同时部署 node_exporter）。

## 6. 排查常见问题

- **target 显示 DOWN + 401**：`admin_token` 文件内容与进程启动环境变量 `GB_ADMIN_TOKEN` 不一致（注意末尾不能带 `\r\n`）。
- **target 显示 DOWN + connection refused**：进程未启动、端口未监听，或 Prometheus 容器未使用 host 网络无法访问 `127.0.0.1`。
- **`/readyz` 未就绪**：直接 `curl http://127.0.0.1:<port>/readyz` 查看逐项检查 JSON；该端点免鉴权，不受 token 影响。
