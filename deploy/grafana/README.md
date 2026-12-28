# Grafana 看板资源（gb_server）

预置 Grafana 数据源（Prometheus 指标 + Loki 日志）与《gb_server 运行总览》看板，配合 [Prometheus 抓取配置](../prometheus/README.md) 使用。
**完整接入步骤、面板清单 / PromQL、告警联动与排障见 [Prometheus 说明第 7 节](../prometheus/README.md#7-grafana-看板接入)。**

## 目录

| 路径 | 作用 |
|---|---|
| `docker-compose.yml` | Linux 一键起 Prometheus + Grafana + Loki + Promtail（host 网络） |
| `provisioning/datasources/prometheus.yml` | 预置数据源 `gb-prometheus`（uid 固定，指向 `http://127.0.0.1:9091`） |
| `provisioning/datasources/loki.yml` | 预置日志数据源 `gb-loki`（uid 固定，指向 `http://127.0.0.1:3100`） |
| `promtail-config.yml` | Promtail 按 7 个服务目录采集 `../../logs/<服务>/*.log`（排除 `*.console.log`），解析 C++ / Go 两种格式并打 `app`、`instance_name`、`level` 标签 |
| `provisioning/dashboards/gb_server.yml` | 看板 provider（文件夹 `gb_server`，30s 重扫） |
| `dashboards/gb_server_overview.json` | 看板《gb_server 运行总览》：模板变量 `app` / `instance`，按 `instance_name` 展示全部 7 个 C++ 实例（`job="gb_server"`：db1、game1/2、scene1/2、gateway1/2），含每个 game/gateway 各自的 Worker 状态与「抢占式线程池」一行（启用状态 / 配置线程数 / 队列积压 / 任务速率 / 耗时分位）；Go 服务不在此总览内；默认 10s 自动刷新 |
| `dashboards/gb_go_services.json` | 看板《Go 服务运行总览》：12 个面板，全部 `gb_go_*` 指标，展示 login1/mail1/chat1（HTTP / NATS / etcd 时延与连接） |
| — | 两张看板的所有查询都带 `instance_name!=""`，用于屏蔽换抓取配置前遗留的无 `instance_name` 老序列（Prometheus 默认保留 15 天） |

## 快速开始（Linux）

```bash
# 1) 进程已启动，且 deploy/prometheus/secrets/admin_token 已按 README 第 2 节写好
mkdir -p deploy/prometheus/secrets
printf '%s' "$GB_ADMIN_TOKEN" > deploy/prometheus/secrets/admin_token
chmod 644 deploy/prometheus/secrets/admin_token   # 容器内 Prometheus 以 nobody 运行，需其他用户可读

# 2) 启动监控栈
docker compose -f deploy/grafana/docker-compose.yml up -d
```

打开 `http://127.0.0.1:3300`（`admin` / `GB_GRAFANA_PASSWORD`，未设则 `admin`）→
**Dashboards → gb_server → gb_server 运行总览**。

> - 先确认 `http://127.0.0.1:9091/targets` 中 C++ 的 7 个 target 均为 UP（db1、game1/2、scene1/2、gateway1/2；Prometheus 另配了 login1/mail1/chat1 三个 Go target，不进入本总览）；指标按首次使用出现，刚启动很多面板会暂时 No data。
> - 若「服务存活 (up)」里同一服务出现 0 和 1 两条，先看老序列的标签是否**缺 `instance_name`**：那是换新版抓取配置前残留的历史样本（Prometheus 默认保留 15 天），哪怕当前所有进程都停了也会在时间窗口内显示绿色 1。新版看板已给所有查询加 `instance_name!=""` 并把 `$instance` 的 All 值设为 `.+`，可立即屏蔽老序列；若仍存在重复带名字的序列，才是线上有重复/失效 target，用 `curl -s http://127.0.0.1:9091/api/v1/targets | jq '.data.activeTargets[] | {job,scrapeUrl,health,instance_name:.labels.instance_name}'` 定位并删除旧条目后重载 Prometheus。
> - 进程退出后，**瞬时值 Stat 面板**（运行时长、当前连接数、Worker 过载、中间件连接状态、生效的 Lua 版本、线程池启用状态、配置线程数、Go 的进程运行时长）都加了 `and on(instance_name) (up{...} == 1)` 与存活联动：进程不在时显示 No data，不再用 `lastNotNull` 回溯显示停机前最后一个值（例如 8.25 s / 16.1 s / 18.3 s 这类幽灵数值）。「构建版本」表是版本台账，仍保留历史行。
> - 日志采集：启动后 `docker logs --tail 20 gb-promtail` 无报错，访问 `http://127.0.0.1:3100/ready` 返回 `ready`，再在 Grafana **Explore** 选 `gb-loki` 查询。
> - 默认端口 3300；被占用或想换端口：`GB_GRAFANA_PORT=3001 docker compose -f deploy/grafana/docker-compose.yml up -d`（需重建容器才生效），访问 3001。
> - 完整上线/验收清单见 [监控栈上线操作清单](../MONITORING_CHECKLIST.md)。
> - Docker Desktop（Windows/macOS）不支持 host 网络，按 [第 7.2 节](../prometheus/README.md#72-方式-b手工容器--已有-grafana) 的方式 B 手工接入。
> - 已有 Grafana、不想用 compose：直接挂载本目录 `provisioning/` 与 `dashboards/`（见第 7.2 节 B1）。

## 在 Grafana 看日志

左侧 **Explore** → 数据源选 `gb-loki` → 输入 LogQL：

| 用途 | LogQL |
|---|---|
| 某服务的全部日志 | `{app="game"}` |
| 某实例的错误日志 | `{app="game", instance_name="game2", level=~"error\|critical"}` |
| 按 trace_id 跨服务查链路 | `{job="gb_server"} \|= "tid=aabb1234"` |
| 按关键字过滤 | `{app="login"} \|= "502"` |
| 警告及以上（跨 C++/Go） | `{level=~"warn\|error\|critical"}` |
| 统计近 5 分钟告警量 | `sum by (app) (count_over_time({level=~"warn\|error\|critical"}[5m]))` |

标签说明：`app` / `instance_name` 与 Prometheus 的 `gb_server`、`gb_go` 标签一致，可对照指标；`level` 已由 Promtail 归一（C++ spdlog 的 `warning` 映射为 `warn`，与 Go zap 一致），所以直接 `level="warn"` 或 `level=~"warn|error|critical"` 即可覆盖全部服务，原始日志行内容不变。`*.console.log` 与 `logs/_panel/` 不采集，避免重复；trace_id 留在日志行内不做标签（避免高基数），用 `|=` 检索即可。

## 维护

- 改看板：编辑 `dashboards/gb_server_overview.json`，provider 30s 内自动重载，无需重启容器。
- 在 Grafana 界面里临时调面板保存后只存在 Grafana 库中，**不会写回**本目录 JSON；要固化请改 JSON。
- `provisioning/datasources/prometheus.yml` 是只读数据源（`editable: false`），改地址请改文件后重启 Grafana。
- 不要在这里放 Grafana 管理员口令；用环境变量 `GB_GRAFANA_PASSWORD` 注入。
