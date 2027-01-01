# 运维手册（上线、发布、排障）

服务怎么起、配置怎么改看 [全流程教程](../DEPLOY_GUIDE.md)；脚本命令速查看
[启动与部署脚本](../SCRIPTS.md)。这篇只管上线前后运维要操心的事：
**启动前要给什么、端口在哪、怎么发版回滚、改 Lua 怎么不重启、出问题先查什么**。

## 1. 启动前必须准备的东西

所有进程启动时都读 `resource/config/.env`（不入库，模板是 `.env.example`）。不想手写就跑：

```bash
./tools/init_env.sh        # Windows: tools\init_env.bat
```

它会生成/补全 `.env`（含随机 `GB_ADMIN_TOKEN`、`GB_ADVERTISE_IP` 等），并同步写 Prometheus 用的
token 文件。必须确认的几项：

| 变量 | 给谁用 | 说明 |
|---|---|---|
| `GB_ADMIN_TOKEN` | 所有进程 | admin 管理面（`/metrics`、`/admin/*`）的 Bearer 鉴权，**至少 16 字符** |
| `GB_ADVERTISE_IP` | 所有进程 | 别的进程和客户端连你用的真实 IP，不能填 `0.0.0.0` |
| `GB_BIND_IP` | 所有进程 | 监听地址，可填 `0.0.0.0` |
| `GB_PG_*` / `GB_REDIS_*` | db 等 | PG 必须有口令；Redis 不在本机时必须有口令 |
| `GB_NATS_URL` / `GB_ETCD_URL` | 各进程 | 中间件地址 |

缺关键变量或 token 太短，进程会直接退出（退出码 1）并在日志写明原因，不会带病运行。
口令、token 不要写进 `config.yml`，也不要用环境变量以外的方式注入（细节见 [安全模块](../../cpp_services/base/security/README.md)）。

## 2. 端口和进程速查

端口公式：`port_bases[类型] + APP_TYPE × port_stride + (实例号 - 1)`；
`port_stride=100`，`port_bases` 为 tcp=11000、http=20000、admin=30000、go_http=18000。
实例号从 1 开始，所以同类型每多一个实例，端口 +1。实例 1 的端口：

| 进程 | 服务名 | 业务 TCP | 业务 HTTP | admin | Go http |
|---|---|---|---|---|---|
| `db_server` | db | 11100 | 20100 | 30100 | — |
| `game_server` | game | 11200 | — | 30200 | — |
| `scene_server` | scene | 11300 | — | 30300 | — |
| `gateway_server` | gateway | 11400 | — | 30400 | — |
| `login-server`（Go） | login | — | — | — | 18500 |
| `mail-server`（Go） | mail | — | — | — | 18600 |
| `chat-server`（Go） | chat | — | — | — | 18700 |

- C++ 的 admin 端口监听 `GB_BIND_IP`，负责 `/healthz`、`/livez`、`/readyz`、`/metrics`、`/version` 和 `/admin/*`。
  admin 端口能访问到就等价于拿到了管理权限，生产环境用内网 / 防火墙 / SSH 隧道限制，不要直接暴露公网。
- Go 服务没有单独 admin 端口，运维接口直接挂在业务 HTTP 端口上（`/metrics`、`/healthz`、`/readyz`）。
- 启动时会展开整张端口表并检查全局唯一，冲突直接启动失败。

配置里容易改坏的地方（完整字段见 [配置说明](../../resource/config/README.md)）：

```yaml
port_stride: 100
lua:
  watch: false          # 线上关闭自动重载，改脚本走 GM 热更接口
  debug: false          # 线上关闭 Lua 调试库
  entry: ""             # 留空按服务推导；主线程默认 common/main_worker.lua
```

## 3. 发版与回滚

### 3.1 常规二进制发版

1. 构建：`cmake --preset conan-debug && cmake --build --preset conan-debug --parallel`
   （Linux 先按 [Profiles](../../profiles/README.md) 用 clang/gcc profile，Go 用 `cd go_services && make build`）。
2. 停旧进程（`Ctrl+C` 或 TERM → 四阶段优雅关闭，退出码 0），替换 exe 和 `resource/` 下的配置/协议文件。
3. 启动后确认环境变量已生效，再看探针：
   - `GET http://127.0.0.1:<admin端口>/healthz`：进程活着
   - `GET .../livez` / `GET .../readyz`：逐项就绪，未就绪返回 503 并列出哪项没好
   - `GET .../metrics`（带 token）：指标正常输出
4. 有问题就换回旧二进制/旧配置重启。

当前的 GitHub Actions 代码检查项（含 GitHub 托管 C++ 编译）见 [CI 与代码检查说明](../CI_CD.md)（本期不做自动部署）。

### 3.2 改 Lua 不用重启（热更新）

脚本唯一来源就是 `script/` 目录，没有版本目录。`common/` 放公共代码，`server/<服务>/main.lua`
是各服务入口（主线程是 `common/main_worker.lua`）。

- **开发环境**：`lua.watch: true`，保存后约 1 秒自动生效。
- **线上**：`lua.watch: false`，改完脚本后按顺序调 admin 接口（每个实例的 admin 端口都要各调一次）：

```bash
# 1) 只预检，不生效
curl -X POST http://127.0.0.1:30200/admin/lua/reload -H "Authorization: Bearer $GB_ADMIN_TOKEN" \
  -H 'Content-Type: application/json' -d '{"dry_run":true}'
# 2) 先灰度一个 Worker
... -d '{"workers":[0]}'
# 3) 全部生效
... -d '{}'
# 4) 有问题就回滚到上一次成功的版本
curl -X POST http://127.0.0.1:30200/admin/lua/rollback -H "Authorization: Bearer $GB_ADMIN_TOKEN" -d '{}'
# 5) 看当前版本和最近结果
curl http://127.0.0.1:30200/admin/lua/status -H "Authorization: Bearer $GB_ADMIN_TOKEN"
```

- 需要跨热更保存的状态，用 `OnHotLeave()` 存、`OnHotEnter()` 恢复。Lua 全局变量和闭包不会自动保留。
- 多机部署要逐台执行。

### 3.3 监控和告警

- 一键流程和验收命令见 [监控栈上线操作清单](../../deploy/MONITORING_CHECKLIST.md)。
- 抓取配置和告警规则在 `deploy/prometheus/`，说明见 [Prometheus 说明](../../deploy/prometheus/README.md)。
- Grafana 用 `deploy/grafana/docker-compose.yml` 启动，访问 `http://127.0.0.1:3300`
  （`admin` / `GB_GRAFANA_PASSWORD`，没设则是 `admin`；`GB_GRAFANA_PORT` 可换端口）。

## 4. 排障先看这张表

| 现象 | 先查什么 |
|---|---|
| 启动就退出，退出码 1 | 日志第一行通常写明了：缺 `GB_ADMIN_TOKEN` / 口令、token 短于 16 位、地址非法、`-t`/`-r` 参数不对 |
| `/readyz` 返回 503 | 响应体会列出未就绪项；看启动日志里 `[Server]` 和 admin 日志 |
| `/metrics` 返回 401 | token 不对或没带；Prometheus 侧核对 `secrets/admin_token` 和服务用的 `GB_ADMIN_TOKEN` 是否一致（注意文件末尾别有换行） |
| db 登录/注册接口返回 429 | 触发了限流（登录 IP 30 次/分、用户名 10 次/分、注册 IP 10 次/分），等窗口过期或调配置 |
| db 返回 500 / Redis 连不上 | 查 `GB_REDIS_PASSWORD`、Redis 是否在跑；连接池会自动重连（指标 `gb_redis_connected`） |
| Lua 改完没生效 | 看 `lua.watch`、调 `/admin/lua/status` 看 `current`、确认打对了 admin 端口；语法错误会被预检拦下 |
| 日志里没有 `tid=` | 该请求没带 `X-Trace-Id`，且不在带上下文的异步链里；HTTP 入口会自动生成 |
| 连接/消息类指标不出现 | 指标首次使用时才注册，要有对应流量（连接、收发、重连）才会出现 |
| 多实例只看到一份监控 | 查 `deploy/prometheus/prometheus.yml` 的 targets 是否覆盖了 2 号实例端口（30201/30301/30401） |

更多脚本级问题（端口冲突、Go 探针、面板、`.bat` 中文报错等）见 [启动脚本·常见问题](../SCRIPTS.md#11-常见问题)。

## 5. 密钥和证书

- `GB_ADMIN_TOKEN`、PG/Redis 口令由部署环境注入并定期轮换，不入仓库、不进镜像；
  换 token 后记得同时更新 `deploy/prometheus/secrets/admin_token` 并**重启服务**。
- `resource/ssl/` 下的私钥和证书已被 `.gitignore` 忽略。开发测试证书用 `tools/gen_dev_certs.sh` 生成，
  不能用于生产；生产证书在部署时注入。
- 历史提交里出现过旧口令和旧证书，已全部轮换；如果发现哪里还写死着旧值，按安全流程处理。
