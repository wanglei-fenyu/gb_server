# 运维手册（operations）

面向部署、值守与排障：启动前置、端口、配置项、发布与回滚流程。安全细节见
[安全模块](../../src/security/README.md)，监控指标见 [可观测模块](../../src/observability/README.md)。

## 1. 启动前置

启动任一进程（`db` / `game` / `scene` / `gateway` / `login` / `mail` / `chat`）前必须设置：

```bat
:: Windows（建议在 cmd 会话内先设置，勿写进仓库）
set GB_ADMIN_TOKEN=<至少 16 字符的随机字符串>
set GB_PG_PASSWORD=<PG 口令>
set GB_REDIS_PASSWORD=<Redis 口令>
```

```bash
# Linux
export GB_ADMIN_TOKEN=<至少 16 字符的随机字符串>
export GB_PG_PASSWORD=<PG 口令>
export GB_REDIS_PASSWORD=<Redis 口令>
```

- `GB_ADMIN_TOKEN`：所有进程必填，admin 管理面 Bearer 鉴权使用（`<admin><token>env:GB_ADMIN_TOKEN</token>`）。
- `GB_PG_PASSWORD` / `GB_REDIS_PASSWORD`：`db_server` 必填；PG 必须配置口令，Redis 非本机（非 `127.0.0.1/localhost/::1`）必须配置口令。
- 缺失或长度不足时进程 **fail-fast**，日志写明原因并以退出码 `1` 结束。`start_process.bat/.sh` 启动前也会检查这些环境变量。
- 口令/密钥只支持 `env:` / `file:` 注入，配置文件中禁止明文（详见 [安全模块](../../src/security/README.md)）。

启动命令示例（构建产物在 `build/<config>/<config>/bin/`）：

| 进程 | 预设 | APP_TYPE | 业务 TCP | 业务 HTTP | admin（instance_id=1） |
|---|---|---|---|---|---|
| `db_server` | `-s db` | 1 (`APP_DB`) | 11100 | 20100 | **GB_BIND_IP:30100** |
| `game_server` | `-s game` | 2 (`APP_GAME`) | 11200 | — | **GB_BIND_IP:30200** |
| `scene_server` | `-s scene` | 3 (`APP_SCENE`) | 11300 | — | **GB_BIND_IP:30300** |
| `gateway_server` | `-s gateway` | 4 (`APP_GATEWAY`) | 11400 | — | **GB_BIND_IP:30400** |
| `login-server` (Go) | `-s login` | 5 (`APP_LOGIN`) | — | 18500 (`go_http`) | — |
| `mail-server` (Go) | `-s mail` | 6 (`APP_MAIL`) | — | 18600 (`go_http`) | — |
| `chat-server` (Go) | `-s chat` | 7 (`APP_CHAT`) | — | 18700 (`go_http`) | — |

> admin 监听 `GB_BIND_IP`（默认 `0.0.0.0`，包含回环）；若只允许内网访问，可保持 `127.0.0.1`，或由 SSH 隧道/反向代理暴露。

## 2. 配置参考（`config.yml` + `.env`）

敏感信息只在 `res/config/.env`（不入库，模板 `.env.example`），`res/config/config.yml` 用 `${KEY}` 引用；
进程环境变量优先、`.env` 兜底（注入同名变量即可覆盖文件中的值），缺 key 立即 fail-fast 并报出 yml 路径 + key 名。C++ 与 Go 共用这一份。

### 2.1 密钥与认证

```yaml
pgsql:
  host: "${GB_PG_HOST}"
  port: "${GB_PG_PORT}"
  user: "${GB_PG_USER}"
  password: "${GB_PG_PASSWORD}"
  database: "${GB_PG_DATABASE}"
redis:
  host: "${GB_REDIS_HOST}"
  password: "${GB_REDIS_PASSWORD}"
admin:
  token: "${GB_ADMIN_TOKEN}"    # 至少 16 字符
session:
  ttl_sec: 86400               # token 有效期，范围 60..2592000
```

### 2.2 端口公式

`port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`，
`app_type` 为连续 `APP_TYPE` 枚举值（1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat），
`kind` ∈ `tcp / http / admin / go_http`，`port_stride=100`，实例号从 **1** 起（1..100）。
按服务类型自动分块，每一类都从 1 开始编号且互不冲突；加载器仍校验端口全局唯一、app_type 合法、服务名已登记，冲突直接启动失败。

```yaml
port_stride: 100
port_bases:
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }
instances:
  db:      [1]
  game:    [1]
  scene:   [1]
  gateway: [1]
  login:   [1]
  mail:    [1]
  chat:    [1]
```

多实例用 `tools/gen_deploy.py --login 3` 生成 `login1/ login2/ login3/`（每个目录含 exe 与专属 `.env`），
脚本按每类从 1 开始的实例号重写 `instances:` 段并列出端口清单。exe 路径用 `--bin-dir`（C++，默认 `build/Debug/Debug/bin`）
与 `--go-bin-dir`（Go，不指定时自动查 `--bin-dir` 与 `go_services/bin`）分别指定，可一次生成 C++ + Go 全套服务：

```bash
python tools/gen_deploy.py --login 3 --gateway 3 --scene 1 --mail 1 --chat 1 --force \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin
```

C++ 与 Go 统一使用 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <res>`；Go 侧仍支持 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 覆盖。

### 2.3 日志与 Lua

```yaml
log:
  level: info
  dir: log4
  console: true
  async: true
  max_size_mb: 100
  max_files: 10
lua:
  watch: false
  debug: false
  watch_interval_ms: 500
  debounce_ms: 400
  dir: ../script
  entry: ""              # 留空按服务推导 server/<service>/main.lua
```

## 3. 发布与回滚

### 3.1 常规二进制发布

1. 全量构建：`cmake --preset conan-debug` + `cmake --build --preset conan-debug --parallel`（Linux 用 `clang_debug_pr`）。
2. 停止旧进程（SIGTERM/`taskkill` → 四阶段优雅关闭，退出码 0），替换二进制与 `res/`（`res/config`、`res/proto` 等）。
3. 启动前确认环境变量已设置；查看日志与 admin 探针：
   - `GET http://127.0.0.1:<admin_port>/healthz`（进程存活）
   - `GET .../livez` / `GET .../readyz`（逐项就绪，未就绪 503）
   - `GET .../metrics`（带 token）
4. 失败时回退旧二进制/配置重启。旧证书、旧口令需按安全流程轮换（见 [安全模块](../../src/security/README.md)）。

### 3.2 Lua 脚本热更新（不重启进程）

脚本以 `script/` 源文件为唯一来源，无版本目录/manifest；目录分为 `common/`（共用库/引导）、
`server/<服务>/main.lua`（各服务入口，`lua.entry` 留空时自动推导）、`debug/`（LuaPanda）：

- **开发**：`watch=true`，保存文件约 1 秒自动生效。
- **线上**：`watch=false`，改完线上脚本后执行 GM 命令：
  1. `POST /admin/lua/reload` `{"dry_run":true}` —— 只预检编译；
  2. `POST /admin/lua/reload` `{"workers":[0]}` —— 灰度单 Worker；
  3. `POST /admin/lua/reload` `{}` —— 全量；
  4. 异常时 `POST /admin/lua/rollback` `{}` 切回上一次成功快照（内存 last-good）；
  5. `GET /admin/lua/status` 查看当前/上次版本与最近结果。
- 每个进程的 admin 端口不同（实例 1：30100 / 30200 / 30300 / 30400），需逐进程下发；多机逐台执行。
- 钩子 `OnHotLeave()` / `OnHotEnter()` 用于保存/恢复 Lua 状态。完整流程与边界见 [Lua 与热重载](../../src/script/README.md)。

### 3.3 告警阈值、抓取与看板

- Prometheus 抓取配置与告警规则在 `deploy/prometheus/`，说明见 [Prometheus 部署说明](../../deploy/prometheus/README.md)。
- Grafana 看板：`deploy/grafana/` 带预置数据源（`gb-prometheus`）与《gb_server 运行总览》看板，Linux 下 `docker compose -f deploy/grafana/docker-compose.yml up -d` 后访问 `http://127.0.0.1:3000`（`admin` / `GB_GRAFANA_PASSWORD`）；接入步骤与排障见 [Prometheus 说明第 7 节](../../deploy/prometheus/README.md#7-grafana-看板接入)。
- 看板只做可视化；告警仍由 `alert_rules.yml` 判定（通知需 Alertmanager），或在 Grafana Alerting 里直接查询同一数据源另配通知，二选一避免重复。

## 4. 排障 FAQ

| 现象 | 排查 |
|---|---|
| 启动即退出，退出码 1 | 看日志：缺 `GB_ADMIN_TOKEN`/`GB_PG_PASSWORD`/`GB_REDIS_PASSWORD`、admin token 短于 16 字符、`<log>`/`<lua>`/地址配置非法，或 CLI `-t`/`-r` 非法 |
| `/readyz` 返回 503 | 响应体逐项列出未就绪项（如 `server` 未启动完成）；看启动日志中的 `[Server]`/admin 日志 |
| `/metrics` 401 | 缺少或错误的 `Authorization: Bearer <GB_ADMIN_TOKEN>`；Prometheus 检查 `secrets/admin_token` 文件内容与进程 token 一致 |
| db_server 认证接口 429 | 触发了限流：登录 IP 30/min、用户名 10/min、注册 IP 10/min；等待窗口过期或调整配置后重试 |
| db_server 500 / Redis 不可用 | 检查 `GB_REDIS_PASSWORD`、Redis 是否监听；进程内 Redis 连接池会自动重连（指标 `gb_redis_connected`、`gb_redis_reconnect_*`） |
| Lua 热更新没生效 | `GET /admin/lua/status` 看 `watch` 与 `current`；检查是否打到了对应的 admin 端口；语法错误会被预检拦截（`compile failed`） |
| 日志没有 `tid=` | 请求未带 `X-Trace-Id` 且不在带上下文的异步回调内；HTTP 入口会自动生成并回写响应头 |
| 连接/消息指标不出现 | 指标按首次使用出现，启动后需有对应流量（连接、收发、RPC、重连等）才会注册 |

## 5. 定时轮换与合规提醒

- `GB_ADMIN_TOKEN`、`GB_PG_PASSWORD`、`GB_REDIS_PASSWORD` 由部署系统注入并定期轮换，禁止写入仓库/镜像。
- `res/ssl/` 下的 `*.key/*.crt/*.csr/*.srl/*.pem` 已被 `.gitignore` 忽略，开发证书用 `tools/gen_dev_certs.sh`（或 `.bat`）生成，生产证书部署期注入。
- 旧的口令 `fengyu` 与旧证书曾进入过 Git 历史，需人工轮换；`script/` 中已无写死口令（历史测试脚本已归档到 `tests/lua/legacy/` 并改为读取 `GB_*` 环境变量，旧 `test/` 目录已删除）。
