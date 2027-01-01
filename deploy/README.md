# 部署配置（deploy）

一句话：**放运维侧配置的地方**：Prometheus 的抓取与告警规则，以及 Grafana 的预置数据源 / 看板。
项目本身没有业务服务的 Docker 编排；CI 代码检查（含 GitHub 托管 C++ 编译）见 [CI 与代码检查说明](../docs/CI_CD.md)（本期不做自动部署）；`grafana/docker-compose.yml` 只用于拉起监控栈。

> 🚀 想从零把服务跑起来：看 [从 0 到部署启动 · 全流程教程](../docs/DEPLOY_GUIDE.md)，
> 其中「模块七：运维检测怎么配置」逐步讲本目录的 Prometheus 配置、token 文件、告警规则与 Grafana 看板。
>
> ✅ 想直接照着执行（启动服务 → 起监控 → 验收 → 排障）：看 [监控栈上线操作清单](MONITORING_CHECKLIST.md)。

## 目录里有什么

| 路径 | 作用 |
|---|---|
| `MONITORING_CHECKLIST.md` | 监控栈上线/验收清单（含多实例 target、端口冲突处理、常见问题） |
| `prometheus/prometheus.yml` | 抓取配置：job `gb_server`（db1 + game1/2 + scene1/2 + gateway1/2，多实例用 `instance_name` 标签区分）、job `gb_go`（login/mail/chat），15s 间隔，`bearer_token_file` |
| `prometheus/alert_rules.yml` | 3 条告警：`TargetDown`（1m critical）、`LoginFailedBurst`（5m > 100）、`RateLimitBurst`（5m > 20） |
| `prometheus/README.md` | 部署步骤、`promtool` 校验、Grafana 看板接入（第 7 节）、Docker host 网络运行、排查 |
| `prometheus/secrets/` | 放 `admin_token` 文件，**已被 `.gitignore` 忽略**，禁止提交真实 token |
| `grafana/docker-compose.yml` | Linux 一键起 Prometheus + Grafana（host 网络，仅监控栈；`GB_GRAFANA_PORT` 可换端口，默认 3300） |
| `grafana/provisioning/` | 预置数据源 `gb-prometheus`（uid 固定）与看板 provider（文件夹 `gb_server`，30s 重扫） |
| `grafana/dashboards/gb_server_overview.json` | 预置看板《gb_server 运行总览》：8 行 23 面板，模板变量 `app`（含「登录链路与转发」行：`gate 转发与 game 回包速率`、`转发丢弃原因速率`） |
| `grafana/README.md` | Grafana 目录说明与快速开始 |

## 接入前提

1. 每个进程按 `config.yml` 端口分块规则（`port_bases.admin + app_type * port_stride + (实例号 - 1)`，实例号从 1 起）启动 admin 端口（监听 GB_BIND_IP，默认 0.0.0.0）；
2. 在 `resource/config/.env` 中设置 `GB_ADMIN_TOKEN`（至少 16 字符，`config.yml` 用 `${GB_ADMIN_TOKEN}` 引用）；
3. 把同一个 token 写到 `deploy/prometheus/secrets/admin_token`，与 `prometheus.yml` 的
   `bearer_token_file: /etc/prometheus/secrets/admin_token` 对应。
4. 需要看板时：`deploy/grafana/` 已带预置数据源与《gb_server 运行总览》，Grafana 本身不需要 token，
   只需能访问 Prometheus（`docker compose -f deploy/grafana/docker-compose.yml up -d`，见 `grafana/README.md`）。

抓取目标与鉴权细节见 [Prometheus 部署说明](prometheus/README.md)，
Grafana 看板接入见 [Prometheus 说明第 7 节](prometheus/README.md#7-grafana-看板接入) 与 [Grafana 资源](grafana/README.md)，
端点与指标清单见 [可观测模块](../cpp_services/base/observability/README.md)。

## 快速核对

```bash
# 规则文件语法检查
promtool check rules deploy/prometheus/alert_rules.yml
promtool check config deploy/prometheus/prometheus.yml

# 手动看某个进程的指标
curl -s -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30100/metrics | grep '^gb_'

# 全链路自测（项目根执行；需先 start_all 起 db/game/gateway/login）
start_robot.bat -n 3        # Windows；Linux 用 ./start_robot.sh -n 3
```

> 指标按首次使用出现：刚启动没有流量时很多 `gb_*` 看不到，属正常。

## 相关文档

- [运维手册（启动前置、端口、发布回滚、排障）](../docs/operations/README.md)
- [可观测模块（admin / trace / 指标全表）](../cpp_services/base/observability/README.md)
- [配置说明](../resource/config/README.md)
- [Go 服务使用手册（日志 / 指标 / etcd / 管理面）](../go_services/USAGE.md)、[Go 服务看板](grafana/dashboards/gb_go_services.json)
