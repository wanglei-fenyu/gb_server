# gb_server Prometheus 监控接入

> 📖 项目手册总索引：[docs/README.md](../../docs/README.md)；运维专题见 [operations](../../docs/operations/README.md)。

本目录提供 Prometheus 抓取配置与告警规则示例，接入对象是每个进程内置的 admin HTTP 服务（监听 `GB_BIND_IP`，默认 `0.0.0.0`）。
C++ 进程走 job `gb_server`（`gb_*` 指标），Go 服务走 job `gb_go`（`gb_go_*` 指标，直接在 `go_http` 端口暴露 `/metrics`）；
两者共用同一个 Bearer token 与 `resource/config/config.yml` 的 `admin.token`。

## 1. 端口与端点

| 进程 | admin 端口（instance_id=1） | 说明 |
|---|---|---|
| `db_server` (`APP_DB=1`) | 30100 | `port_bases.admin + app_type * port_stride + (实例号 - 1)` |
| `game_server` (`APP_GAME=2`) | 30200 | 同上，`app_type=2` |
| `scene_server` (`APP_SCENE=3`) | 30300 | 同上，`app_type=3` |
| `gateway_server` (`APP_GATEWAY=4`) | 30400 | 同上，`app_type=4` |

Go 服务**没有独立 admin 端口**，`/metrics` 直接挂在 `go_http` 端口（job `gb_go`）：

| 进程 | go_http 端口（instance_id=1） | 说明 |
|---|---|---|
| `login-server` (`APP_LOGIN=5`) | 18500 | `port_bases.go_http + app_type * port_stride + (实例号 - 1)` |
| `mail-server` (`APP_MAIL=6`) | 18600 | 同上，`app_type=6` |
| `chat-server` (`APP_CHAT=7`) | 18700 | 同上，`app_type=7` |

Go 侧自定义指标（`go_services/internal/common/metrics`，见 [Go 服务约定](../../go_services/README.md)）：
`gb_go_http_requests_total` / `gb_go_http_request_duration_seconds` / `gb_go_http_requests_in_flight`、
`gb_go_nats_messages_published_total` / `gb_go_nats_calls_total` / `gb_go_nats_call_duration_seconds` /
`gb_go_nats_connected`、`gb_go_etcd_connected` / `gb_go_etcd_connect_failures_total` /
`gb_go_etcd_operations_total`、`gb_go_build_info` / `gb_go_uptime_seconds`。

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
  - 抢占式线程池：`gb_thread_pool_enabled`、`gb_thread_pool_threads`、`gb_thread_pool_pending_tasks`、
    `gb_thread_pool_tasks_submitted_total` / `_executed_total` / `_discarded_total`、
    `gb_thread_pool_task_duration_seconds`（按 `thread_pool.<服务名>` 配置，未配置该服务的进程前两项登记为 0）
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
sudo chmod 644 /etc/prometheus/secrets/admin_token   # 运行 Prometheus 的用户（容器内是 nobody）必须可读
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

启动后访问 `http://127.0.0.1:9091/targets`，应看到 `gb_server` 任务下 7 个与 `gb_go` 任务下 3 个 target 均为 `UP`（与 `tools/quick_start.py` 的 LAYOUT 一致：db1、game1/2、scene1/2、gateway1/2 + login1/mail1/chat1）；在 `http://127.0.0.1:9091/graph` 查询 `up{job="gb_server"}` / `up{job="gb_go"}` 可验证。

## 5. 告警规则

`alert_rules.yml` 内置七条规则（C++ 3 条 + Go 4 条）：

| 告警 | 条件 | 含义 |
|---|---|---|
| `GbServerTargetDown` | `up{job="gb_server"} == 0` 持续 1m | 进程退出 / admin 不可达 / token 不一致 |
| `GbServerLoginFailedBurst` | 5 分钟登录失败 > 100 | 撞库或暴力破解 |
| `GbServerRateLimitBurst` | 5 分钟触发限流 > 20 | 限流频繁触发 |
| `GbGoTargetDown` | `up{job="gb_go"} == 0` 持续 1m | Go 服务退出 / go_http 不可达 / token 不一致 |
| `GbGoHttp5xxBurst` | 5 分钟 `gb_go_http_requests_total{code=~"5.."}` > 20 | Go HTTP 接口异常 |
| `GbGoNatsDisconnected` | `gb_go_nats_connected == 0` | Go 侧 NATS 断连 |
| `GbGoEtcdConnectFailures` | 5 分钟 `gb_go_etcd_connect_failures_total` > 5 | Go 侧 etcd 连接持续失败 |

告警通知需自行接入 Alertmanager（`gb_server` 的进程内置指标不包含主机资源指标，建议同时部署 node_exporter）。

## 6. 排查常见问题

- **target 显示 DOWN + 401**：`admin_token` 文件内容与进程启动环境变量 `GB_ADMIN_TOKEN` 不一致（注意末尾不能带 `\r\n`）。
- **target 显示 DOWN + `unable to read authorization credentials ... permission denied`**：token 文件权限 600 且属主不是容器用户（Prometheus 容器以 `nobody`/65534 运行）；`chmod 644 deploy/prometheus/secrets/admin_token`，再 `docker compose -f deploy/grafana/docker-compose.yml restart prometheus`。
- **target 显示 DOWN + connection refused**：进程未启动、端口未监听，或 Prometheus 容器未使用 host 网络无法访问 `127.0.0.1`。
- **`/readyz` 未就绪**：直接 `curl http://127.0.0.1:<port>/readyz` 查看逐项检查 JSON；该端点免鉴权，不受 token 影响。

## 7. Grafana 看板接入

链路与鉴权边界：

```
浏览器 → Grafana:3300 → Prometheus:9091 → 各进程 admin:<端口>/metrics（Bearer token）
         可视化层            抓取/存储层               gb_server
```

- Grafana 只需要能访问 Prometheus 的 HTTP API，**不需要** `GB_ADMIN_TOKEN`；`/metrics` 的 Bearer token 只由 Prometheus 的 `bearer_token_file` 提供。
- 所有抓取序列都带 target 标签 `app` 与唯一实例标签 `instance_name`（`<服务名><实例号>`，如 `game1`）（C++：`db` / `game` / `scene` / `gateway`；Go：`login` / `mail` / `chat`），两份看板顶部都用模板变量 `app` 多选过滤，同一条 PromQL 适用于同类全部服务。
- 仓库已备好开箱即用的资源（`deploy/grafana/`）：

| 路径 | 作用 |
|---|---|
| `deploy/grafana/docker-compose.yml` | 一次启动 Prometheus + Grafana（Linux host 网络） |
| `deploy/grafana/provisioning/datasources/prometheus.yml` | 预置数据源 `gb-prometheus`（uid 固定 `gb-prometheus`，启动即连） |
| `deploy/grafana/provisioning/dashboards/gb_server.yml` | 看板自动加载（文件夹 `gb_server`，30s 重扫） |
| `deploy/grafana/dashboards/gb_server_overview.json` | 预置看板《gb_server 运行总览》（9 行 31 个面板，含抢占式线程池一行） |
| `deploy/grafana/dashboards/gb_go_services.json` | 预置看板《Go 服务运行总览》（12 个面板，全部 `gb_go_*` 指标） |

### 7.1 方式 A：compose 一键起（Linux，推荐）

前置：进程已启动、`GB_ADMIN_TOKEN` 已知（见第 2 节）。

```bash
# 1) token 文件（仓库内路径，已被 .gitignore 忽略；单行、无引号、末尾无换行）
mkdir -p deploy/prometheus/secrets
printf '%s' "$GB_ADMIN_TOKEN" > deploy/prometheus/secrets/admin_token
chmod 644 deploy/prometheus/secrets/admin_token   # 容器内 Prometheus 以 nobody 运行，600 会 permission denied

# 2) 可选：Grafana 管理员密码（不设默认 admin，仅限本地/内网）
export GB_GRAFANA_PASSWORD='换成你的强口令'

# 3) 启动 Prometheus + Grafana
#    默认 Grafana 端口 3300；要换端口用 GB_GRAFANA_PORT=3001（host 网络下即宿主机端口）
docker compose -f deploy/grafana/docker-compose.yml up -d
docker compose -f deploy/grafana/docker-compose.yml ps
```

访问 `http://127.0.0.1:3300`（或 `GB_GRAFANA_PORT` 指定的端口），用户名 `admin`、密码为 `GB_GRAFANA_PASSWORD`（未设置则为 `admin`）→
左侧 **Dashboards → gb_server → gb_server 运行总览**。
（首次用默认 `admin` 登录时 Grafana 可能提示修改密码；生产请直接通过 `GB_GRAFANA_PASSWORD` 设强口令。）

- 如果之前按第 3 节手工启动过容器 `gb-prometheus`，先 `docker rm -f gb-prometheus`，避免同名冲突。
- 已有 Prometheus、只想补 Grafana：`docker compose -f deploy/grafana/docker-compose.yml up -d grafana`
  （同样 host 网络，数据源预置指向 `http://127.0.0.1:9091`）。
- 该 compose 只起**监控栈**，不包含 `gb_server` 进程与 Redis/PG/NATS/etcd。
- `GB_GRAFANA_PASSWORD` / `GB_GRAFANA_PORT` 等 env 仅在重建容器时生效（`up -d` 会重建，`restart` 不会）。
- 多实例：`prometheus.yml` 已列出 game/gateway/scene 的 1、2 号实例 admin 端口
  （30200/30201、30400/30401、30300/30301），共 7 个 C++ + 3 个 Go = 10 个 target。
  只跑单实例时多出来的 2 号实例 target 会 down，删掉对应 target 即可。完整清单见 [监控栈上线操作清单](../MONITORING_CHECKLIST.md)。

验收：

```bash
curl -s http://127.0.0.1:3300/api/health
# {"database":"ok","version":"11.2.0",...}

curl -s -u "admin:${GB_GRAFANA_PASSWORD:-admin}" http://127.0.0.1:3300/api/datasources | grep -o '"uid":"gb-prometheus"'
# "uid":"gb-prometheus"
```

### 7.2 方式 B：手工容器 / 已有 Grafana

**B1. 手工起 Grafana（Linux host 网络，仍挂载预置文件）**

```bash
docker run -d --name gb-grafana --network host \
  -e GF_SECURITY_ADMIN_PASSWORD="${GB_GRAFANA_PASSWORD:-admin}" \
  -v "$PWD/deploy/grafana/provisioning:/etc/grafana/provisioning:ro" \
  -v "$PWD/deploy/grafana/dashboards:/var/lib/grafana/dashboards:ro" \
  -v gb-grafana-data:/var/lib/grafana \
  grafana/grafana:11.2.0
```

挂载了 `provisioning/` 就不需要手工建数据源/导入看板，且数据源 uid 与看板引用天然对齐。

**B2. 不用 provisioning，在已有 Grafana 界面手工接入**

1. **Connections → Data sources → Add new data source → Prometheus**，按 Grafana 所在形态填 Server URL：

   | Grafana 形态 | URL |
   |---|---|
   | host 网络（与 Prometheus 同机） | `http://127.0.0.1:9091` |
   | Docker Desktop（bridge） | `http://host.docker.internal:9091` |
   | 不同主机 | `http://<Prometheus 主机或反代>:9091` |

   点 **Save & test** 应显示 *Successfully queried the Prometheus API*。
2. **导入看板**：Dashboards → New → Import → Upload `deploy/grafana/dashboards/gb_server_overview.json`。
   > 看板 JSON 里面板按 `"uid": "gb-prometheus"` 引用数据源；界面手工新建的数据源 UID 是随机的，
   > 导入后若提示找不到数据源或面板无数据：改用 B1 挂载 provisioning（推荐），
   > 或把 JSON 中所有 `"uid": "gb-prometheus"` 替换为你的数据源 UID（数据源设置页 URL 里可见）再导入。
3. **Docker Desktop（Windows/macOS）注意**：容器内 `127.0.0.1` 指向容器自身，host 网络也不可用：
   - Prometheus 容器抓不到宿主机 `127.0.0.1:30300`：把 `prometheus.yml` 的 `targets` 改成
     `host.docker.internal:30300` 等（或在宿主机原生运行 Prometheus，见第 3 节宿主机方式）；
   - Grafana 容器用 `-p 3000:3000` 发布，数据源 URL 填 `http://host.docker.internal:9091`；
   - 同时修改 `deploy/grafana/provisioning/datasources/prometheus.yml` 的 `url` 才能复用预置看板。

### 7.3 预置看板结构

《gb_server 运行总览》（uid `gb-server-overview`，10s 自动刷新，时间范围默认最近 1h）分 9 行：

| 行 | 面板（类型） | PromQL / 数据来源 |
|---|---|---|
| 概览 | 服务存活 (stat) | `up{job="gb_server",app=~"$app"}`（1=UP 绿 / 0=DOWN 红） |
| | 运行时长 (stat) | `gb_uptime_seconds{job="gb_server",app=~"$app",instance_name=~"$instance"}`（指标本身已是秒数） |
| | 当前 TCP 连接数 (stat) | `sum by (instance_name) (gb_connections_current{job="gb_server",app=~"$app"})` |
| | 构建版本 (table) | `gb_build_info{job="gb_server",app=~"$app"}` |
| 连接与消息 | 消息吞吐 (timeseries) | `sum by (instance_name) (rate(gb_messages_received_total{...}[$__rate_interval]))`，sent 同理 |
| | 消息丢弃速率 | `sum by (instance_name, reason) (rate(gb_messages_dropped_total{...}[$__rate_interval]))` |
| | TCP 新建连接速率 | `sum by (instance_name) (rate(gb_connections_total{...}[$__rate_interval]))` |
| | 当前连接数 | `sum by (instance_name) (gb_connections_current{...})` |
| Worker 与背压 | Worker 队列深度 | `max by (instance_name, worker) (gb_worker_queue_depth{...})` |
| | Worker 过载 (stat) | `max by (instance_name, worker) (gb_worker_overloaded{...})`（0 正常 / 1 过载） |
| | Worker 待处理 RPC | `max by (instance_name, worker) (gb_worker_pending_rpcs{...})` |
| | 背压暂停会话 | `sum by (instance_name) (gb_backpressure_paused_sessions{...})` |
| RPC | 调用结果速率 | completed / failed / timeout / cancelled 四个 counter 的 `rate(...[$__rate_interval])` |
| | 往返耗时 P50/P95/P99 | `histogram_quantile(0.95, sum by (le, instance_name) (rate(gb_rpc_duration_seconds_bucket{...}[$__rate_interval])))` |
| 认证与登录风控 | 登录/限流速率 | success / failed / rate_limited 的 `rate(...[$__rate_interval])` |
| | 5 分钟增量 | `sum by (instance_name) (increase(gb_auth_login_failed_total{...}[5m]))`、`sum by (instance_name) (increase(gb_auth_rate_limited_total{...}[5m]))`（与告警同口径：100 / 20） |
| 中间件连接 | 连接状态 (stat) | redis / pg / nats / etcd 四个 `*_connected` gauge（0 DOWN 红 / 1 UP 绿） |
| | 重连与失败速率 | redis/pg 重连尝试与成功、nats 断线、etcd 连接失败 |
| | NATS 发布与丢弃速率 | `gb_nats_messages_published_total`、`gb_nats_messages_dropped_total` |
| Lua 热重载 | 热重载次数（1h 增量） | `sum by (instance_name, result) (increase(gb_lua_reload_total{...}[1h]))` |
| | 生效的 Lua 版本 (stat) | `gb_lua_version_info{...} == 1`，图例 `{{instance_name}} / w{{worker}} v{{version}}` |
| 抢占式线程池 | 线程池启用状态 (stat) | `gb_thread_pool_enabled{...}`（1=启用绿 / 0=未启用红），与 `up` 联动 |
| | 配置线程数 (stat) | `gb_thread_pool_threads{...}`，按 `thread_pool.<服务名>` 启动时确定 |
| | 队列积压 (timeseries) | `max by (instance_name) (gb_thread_pool_pending_tasks{...})` |
| | 任务投递/执行/丢弃速率 | `gb_thread_pool_tasks_submitted_total` / `_executed_total` / `_discarded_total` 的 `rate(...[$__rate_interval])` |
| | 任务耗时 P50/P95/P99 | `histogram_quantile(0.95, sum by (le, instance_name) (rate(gb_thread_pool_task_duration_seconds_bucket{...}[$__rate_interval])))` |

> 表中 `{...}` 省略了公共标签 `job="gb_server",app=~"$app",instance_name=~"$instance"`。所有面板按实例（而非仅按服务）分组，完整表达式以 JSON 为准。

看板使用要点：

- **模板变量 `app` / `instance`**：分别按服务、按实例（`game1`、`game2`…）多选 + All；可组合筛选，例如只看 `game` 服务的 `game2`。
- **`$__rate_interval`**：Grafana 按数据源 `timeInterval: 15s` 取至少 4 个采样点，避免稀疏数据时 `rate` 空窗；告警规则里仍用固定 `[5m]`。
- **No data 属正常**：指标按首次使用出现（`gb_messages_*` 要收发、`gb_auth_*` 只在有认证接口的进程、`gb_rpc_duration_seconds_*` 只统计成功 RPC）；把时间范围拉长到 1h 或先制造流量。
- **抢占式线程池一行**：`enabled` / `threads` / `pending_tasks` 是 gauge，启动时即登记（未配置该服务的进程为 0）；`*_tasks_*_total` 与 `task_duration_seconds_bucket` 只在真正投递/执行过任务后出现，当前没有业务代码投递任务，所以速率与耗时面板为空属正常。出现 `discarded` 才说明有代码在未启用线程池的进程里调用了 `Execute`。
- **`gb_build_info` 的 app 标签**：target 自带 `app`（db/game/scene/gateway），Prometheus 默认 `honor_labels: false`，会把进程自报的 app 改名为 `exported_app`；按 `app=~"$app"` 过滤、看 `version` 即可（预置表格已隐藏多余标签）。
- **告警不在看板里**：预置看板只做可视化，告警口径见 7.5。

### 7.4 常用补充查询（自己加面板用）

| 想看什么 | PromQL |
|---|---|
| 消息字节吞吐（bit/s） | `sum by (app) (rate(gb_messages_bytes_received_total{job="gb_server"}[$__rate_interval])) * 8` |
| 发送失败速率 | `sum by (app) (rate(gb_messages_send_failed_total{job="gb_server"}[$__rate_interval]))` |
| RPC 发起速率（含未完成） | `sum by (app) (rate(gb_rpc_calls_total{job="gb_server"}[$__rate_interval]))` |
| RPC 失败占比 | `sum by (app) (rate(gb_rpc_failed_total{job="gb_server"}[$__rate_interval])) / sum by (app) (rate(gb_rpc_calls_total{job="gb_server"}[$__rate_interval]))` |
| 注册 / 会话签发 | `sum by (app) (rate(gb_auth_register_total{job="gb_server"}[$__rate_interval]))`、`gb_auth_session_issued_total` 同理 |
| 指定 Worker 的 Lua 版本 | `gb_lua_version_info{job="gb_server",app="login",worker="0"} == 1` |
| 中间件断开筛选 | `gb_redis_connected{job="gb_server"} == 0`（pg/nats/etcd 同理） |
| 哪些服务启用了抢占式线程池 | `gb_thread_pool_enabled{job="gb_server"} == 1`（`gb_thread_pool_threads` 看线程数） |
| 线程池任务被丢弃的实例 | `sum by (instance_name) (rate(gb_thread_pool_tasks_discarded_total{job="gb_server"}[$__rate_interval])) > 0` |

### 7.5 告警联动（Grafana 侧）

- 预置的 `alert_rules.yml` 是 **Prometheus 规则**，负责判定；通知需 Alertmanager（项目不带）。
- Grafana 自带 **Alerting → Alert rules**，可直接查询 `gb-prometheus` 数据源并配 Contact points（邮件/Webhook 等）发通知，不依赖 Alertmanager：
  - New alert rule → 查询选 `gb-prometheus` → 表达式填 `explain` 里的 `expr`（如 `increase(gb_auth_login_failed_total[5m]) > 100`）→ 设 For 与阈值 → 关联 Contact point。
  - 同一规则**不要**在 Prometheus + Grafana 两边同时开通知，避免重复。
  - Grafana 自身停机时不会评估其告警；要独立于 Grafana 的告警就部署 Alertmanager，在 `prometheus.yml` 加 `alerting: alertmanagers:`（本项目未附带示例）。
- 进入 Grafana 时 Alert rules 为空属正常（仓库只带了 Prometheus 规则文件）。

### 7.6 排障

| 现象 | 原因 / 处理 |
|---|---|
| 看不到「gb_server 运行总览」 | provisioning 未挂载：检查 compose 的 `./provisioning`、`./dashboards` 挂载；`docker logs gb-grafana` 看 provisioning 报错；文件夹名为 `gb_server` |
| 数据源测试报 `dial tcp 127.0.0.1:9091: connect: connection refused` | Grafana 与 Prometheus 不在同一网络：host 网络用 `127.0.0.1:9091`；Docker Desktop 用 `http://host.docker.internal:9091`；Linux bridge 容器加 `--add-host=host.docker.internal:host-gateway` 或改 host 网络 |
| 面板提示 `Datasource gb-prometheus was not found` | 手工建的数据源 UID 随机，不是 `gb-prometheus`：挂载 provisioning（7.1/B1），或把看板 JSON 里的 uid 替换成你的数据源 UID 后重新导入 |
| 面板全是 No data | 先在 `http://127.0.0.1:9091/targets` 确认 target 全部 UP（第 4 节，多实例配置下应为 10 个：7 个 C++ + 3 个 Go）；在 Explore 跑 `up{job="gb_server"}` / `sum by (app) (gb_connections_current)`；无流量时 `gb_*` 可能尚未出现（拉长时间范围到 1h）；模板变量选了无数据的服务 |
| 选 All 时个别面板为空 | 指标只在部分服务存在（`gb_auth_*` 只在有认证接口的进程、`gb_lua_*` 只在 C++ 服务），属正常 |
| 「抢占式线程池」启用状态全是 0、速率/耗时面板 No data | 符合当前配置：`thread_pool: {}` 表示所有服务都不启动线程池；给需要的服务加 `thread_pool: { scene: 2 }` 并重启该类服务后，`enabled=1` / `threads=2` 才会出现。速率与耗时只在有任务投递后才有数据 |
| 曲线锯齿 / 跳变 | 用 `[$__rate_interval]`（不要写死 `[15s]`）；进程重启 counter 归零时 `rate` 会自动处理 |
| Grafana 端口被占 | `ss -lntp \| grep :3300` 查占用者；用 `GB_GRAFANA_PORT=3001 docker compose ... up -d` 换端口（host 网络下直接换监听端口） |
| 改了 `gb_server_overview.json` 未生效 | provider 每 30s 重扫；确认 JSON 合法、挂载路径正确；`docker logs gb-grafana` 搜 dashboard loading error |
| Grafana 还是默认密码 | 用 `GB_GRAFANA_PASSWORD` 设置强口令；不要把 Grafana 端口暴露到公网（内网 / SSH 隧道 / 反代） |
