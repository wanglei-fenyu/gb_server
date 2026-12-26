# Grafana 看板资源（gb_server）

预置 Grafana 数据源与《gb_server 运行总览》看板，配合 [Prometheus 抓取配置](../prometheus/README.md) 使用。
**完整接入步骤、面板清单 / PromQL、告警联动与排障见 [Prometheus 说明第 7 节](../prometheus/README.md#7-grafana-看板接入)。**

## 目录

| 路径 | 作用 |
|---|---|
| `docker-compose.yml` | Linux 一键起 Prometheus + Grafana（host 网络） |
| `provisioning/datasources/prometheus.yml` | 预置数据源 `gb-prometheus`（uid 固定，指向 `http://127.0.0.1:9091`） |
| `provisioning/dashboards/gb_server.yml` | 看板 provider（文件夹 `gb_server`，30s 重扫） |
| `dashboards/gb_server_overview.json` | 看板《gb_server 运行总览》：7 行 21 面板，模板变量 `app` |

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

> - 先确认 `http://127.0.0.1:9091/targets` 全部 target 均为 UP（当前配置 10 个：db1、game1/2、scene1/2、gateway1/2、login/mail/chat）；指标按首次使用出现，刚启动很多面板会暂时 No data。
> - 默认端口 3300；被占用或想换端口：`GB_GRAFANA_PORT=3001 docker compose -f deploy/grafana/docker-compose.yml up -d`（需重建容器才生效），访问 3001。
> - 完整上线/验收清单见 [监控栈上线操作清单](../MONITORING_CHECKLIST.md)。
> - Docker Desktop（Windows/macOS）不支持 host 网络，按 [第 7.2 节](../prometheus/README.md#72-方式-b手工容器--已有-grafana) 的方式 B 手工接入。
> - 已有 Grafana、不想用 compose：直接挂载本目录 `provisioning/` 与 `dashboards/`（见第 7.2 节 B1）。

## 维护

- 改看板：编辑 `dashboards/gb_server_overview.json`，provider 30s 内自动重载，无需重启容器。
- 在 Grafana 界面里临时调面板保存后只存在 Grafana 库中，**不会写回**本目录 JSON；要固化请改 JSON。
- `provisioning/datasources/prometheus.yml` 是只读数据源（`editable: false`），改地址请改文件后重启 Grafana。
- 不要在这里放 Grafana 管理员口令；用环境变量 `GB_GRAFANA_PASSWORD` 注入。
