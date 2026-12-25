# 部署配置（deploy）

一句话：**放运维侧配置的地方**，目前主要是 Prometheus 的抓取与告警规则。
项目本身没有 Docker 编排或 CI 流水线（之前明确"先不做"）。

> 🚀 想从零把服务跑起来：看 [从 0 到部署启动 · 全流程教程](../docs/DEPLOY_GUIDE.md)，
> 其中「模块七：运维检测怎么配置」逐步讲本目录的 Prometheus 配置、token 文件与告警规则。

## 目录里有什么

| 路径 | 作用 |
|---|---|
| `prometheus/prometheus.yml` | 抓取配置：job `gb_server`，4 个 targets `127.0.0.1:30000/30300/30500/30700`，带 `app` 标签，15s 间隔，`bearer_token_file` |
| `prometheus/alert_rules.yml` | 3 条告警：`TargetDown`（1m critical）、`LoginFailedBurst`（5m > 100）、`RateLimitBurst`（5m > 20） |
| `prometheus/README.md` | 部署步骤、`promtool` 校验、Docker host 网络运行、排查 |
| `prometheus/secrets/` | 放 `admin_token` 文件，**已被 `.gitignore` 忽略**，禁止提交真实 token |

## 接入前提

1. 每个进程按 `config.yml` 端口分块规则（`port_bases.admin + type_slot(app_type) * port_stride + (实例号 - 1)`，实例号从 1 起）启动 admin 端口（监听 GB_BIND_IP，默认 0.0.0.0）；
2. 在 `res/config/.env` 中设置 `GB_ADMIN_TOKEN`（至少 16 字符，`config.yml` 用 `${GB_ADMIN_TOKEN}` 引用）；
3. 把同一个 token 写到 `deploy/prometheus/secrets/admin_token`，与 `prometheus.yml` 的
   `bearer_token_file: /etc/prometheus/secrets/admin_token` 对应。

抓取目标与鉴权细节见 [Prometheus 部署说明](prometheus/README.md)，
端点与指标清单见 [可观测模块](../src/observability/README.md)。

## 快速核对

```bash
# 规则文件语法检查
promtool check rules deploy/prometheus/alert_rules.yml
promtool check config deploy/prometheus/prometheus.yml

# 手动看某个进程的指标
curl -s -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30000/metrics | grep '^gb_'
```

> 指标按首次使用出现：刚启动没有流量时很多 `gb_*` 看不到，属正常。

## 相关文档

- [运维手册（启动前置、端口、发布回滚、排障）](../docs/operations/README.md)
- [可观测模块（admin / trace / 指标全表）](../src/observability/README.md)
- [配置说明](../res/config/README.md)
