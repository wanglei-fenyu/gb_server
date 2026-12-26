# Go 服务 · 使用手册（从零跑起来）

> 设计说明、目录分层与通信约定见 [README.md](README.md)；全项目手册总索引见 [docs/README.md](../docs/README.md)。

---

## 0. 一分钟看懂

`go_services/` 下每个服务（`login=5`、`mail=6`、`chat=7`）都是独立 exe，共用 `go.mod` 与 `internal/common`。
启动参数与 C++ 完全一致：

```
-t <APP_TYPE> -i <实例号 1..100> -e <.env 路径> -r <资源目录>
```

端口按 `port_bases[kind] + app_type * port_stride + (instance_id - 1)` 从
`res/config/config.yml` 计算；有 `-r` 时取 `<res>/config/config.yml`，否则向上最多 6 层查找。
找不到 config.yml 时回退纯环境变量模式（端口由 `SVC_HTTP_ADDR` 决定，仅适合本地调试）。

启动流程固定：加载并校验配置 → 初始化 zap/lumberjack 日志 + `gb_go_*` 指标注册表 → 连 NATS
→（可选）连 etcd 并注册本实例 → 初始化业务模块（注册处理器/路由）→ 监听 HTTP → 优雅退出。

---

## 1. 前置条件

| 项 | 要求 | 怎么检查 |
|---|---|---|
| Go | 1.26+（`nats.go v1.56` 要求） | `go version` |
| NATS | 有一个可达的 NATS 服务 | `GB_NATS_URL` 所指地址可达 |
| 配置 | 根 `res/config/.env` 已按 `.env.example` 填好 | `ls res/config/.env` |
| 工具 | `curl` | `curl --version` |

> 只跑单元测试不需要 NATS / etcd：`cd go_services && go test ./...`。
> Go `login` 需要 C++ `db_server` 的 `/api/login` 上游可达（默认 `http://127.0.0.1:20100`）。

---

## 2. 构建与本地运行

在项目根目录执行：

```bash
# 构建全部 Go 服务
cd go_services
go build -trimpath -o bin/login-server.exe ./cmd/login
go build -trimpath -o bin/mail-server.exe ./cmd/mail
go build -trimpath -o bin/chat-server.exe ./cmd/chat
# Windows 无 make 时可直接用上面三条；有 make 的环境可执行 make build

# 启动（与 C++ 完全一致的启动参数）
./bin/login-server.exe -t 5 -i 1 -e ../../res/config/.env -r ../../res
./bin/mail-server.exe  -t 6 -i 1 -e ../../res/config/.env -r ../../res
./bin/chat-server.exe  -t 7 -i 1 -e ../../res/config/.env -r ../../res
```

启动日志应出现 `服务已启动 app_type=6 service=mail instance=1 http=[::]:18600 ...`。
`18600 = 18000 (go_http) + 6 * 100 + (1 - 1)`；login 为 `18500`、chat 为 `18700`。

**验证**：

```bash
curl -i http://127.0.0.1:18500/healthz                    # 200
curl -i http://127.0.0.1:18500/readyz                     # NATS 已连上才 200
curl -i -X POST http://127.0.0.1:18500/api/login \
  -H 'Content-Type: application/json' -d '{"username":"u","password":"p"}'
curl -i -X POST http://127.0.0.1:18600/api/v1/mail/send -d 'hello'
curl -i -X POST http://127.0.0.1:18700/api/v1/chat/message -d 'hi'
curl -s http://127.0.0.1:18600/metrics | grep '^gb_go_'     # 指标
```

响应都带 `X-Request-ID`，访问日志为单行 JSON（zap），按大小轮转到 `log.dir`。
`/api/login` 返回 `{"code":0,"msg":"ok","data":{"gateway":"<网关 TCP 地址>"}}`，
凭据校验在 C++ `db_server` 完成。

---

## 3. 三种启动方式（按场景选）

### A. 本地最快：纯环境变量模式

不接 `config.yml`（从一个不含 `res/config/config.yml` 的目录启动），回退纯 env 模式：

```bash
SVC_NATS_URL=nats://127.0.0.1:4222 SVC_HTTP_ADDR=127.0.0.1:18080 \
  go run ./cmd/mail -t 6
```

适合临时调接口；**不适合生产**，因为端口不走统一端口表，也没有端口冲突校验。

### B. 接根配置（推荐，与 C++ 一致）

见第 2 节。`-r` 指向项目根 `res`，`-e` 指向 `res/config/.env`，`-t` 决定端口块、服务名与 NATS 队列组。

### C. 多实例 / 生产：部署生成器

```bash
# 在项目根目录执行；生成 login1/、mail1/、chat1/、chat2/ 及一键启停脚本
python tools/gen_deploy.py --login 1 --mail 1 --chat 2 --platform linux \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin --out deploy_prod --force

./deploy_prod/start_all.sh
```

生成器会重写 `deploy_prod/res/config/config.yml` 的 `instances:` 段、写共用 `res/config/.env`、
为每个实例写专属 `.env`，并生成启动脚本（统一 `-t <APP_TYPE> -i <实例号> -e <.env> -r <res>`）。
C++ 与 Go 混合部署时一次指定即可：

```bash
python tools/gen_deploy.py --db 1 --game 1 --scene 1 --gateway 1 \
  --login 1 --mail 1 --chat 1 \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin
```

> 若 exe 未编译，生成器仍会产出可用脚本，并在 `README.md` 列出"缺少 exe（用 --bin-dir / --go-bin-dir 指定）"。

---

## 4. 配置改哪里

### 4.1 三处来源与优先级

| 优先级 | 来源 | 放什么 |
|---|---|---|
| 1（最高） | 命令行 `-t` / `-i` / `-e` / `-r` 与进程环境变量 | 显式覆盖，部署生成器使用 |
| 2 | 实例 `.env`（`-e` / `GB_ENV_FILE` 指定） | 敏感信息、Go 特有参数 |
| 3 | `config.yml` | 结构配置；值用 `${KEY}` 引用上面两层解析出的键 |
| 4 | 代码默认值 | 最后兜底 |

`${KEY}` 缺 key 会立即启动失败，错误信息形如
`config.yml: nats.url 引用了未定义的键 ${GB_NATS_URL}`。

### 4.2 关键 key

| key | 默认 | 说明 |
|---|---|---|
| `-t` / `APP_TYPE` | 编译期确定 | 与可执行文件类型不一致会 fail-fast；login=5, mail=6, chat=7 |
| `-i` / `GB_INSTANCE_ID` | `1` | 实例号 1..100，决定端口块内偏移 |
| `SVC_NAME` | `service_types.<app_type>.name` | 服务名 / NATS 客户端名 |
| `SVC_NATS_QUEUE` | `<SVC_NAME>-svc` | 队列组，同服务多实例共享做负载均衡 |
| `SVC_REQUEST_TIMEOUT` | `2s` | 一次 NATS 请求超时（Go duration 格式） |
| `SVC_SHUTDOWN_TIMEOUT` | `10s` | 优雅退出上限 |
| `SVC_LOG_LEVEL` | `info`（`config.yml` 的 `log.level`） | debug / info / warn / error，运行时可改 |
| `SVC_LOG_DIR` / `SVC_LOG_CONSOLE` / `SVC_LOG_ASYNC` | `log4` / `true` / `true` | 日志目录、控制台双写、异步刷盘 |
| `SVC_LOG_MAX_SIZE_MB` / `SVC_LOG_MAX_FILES` | `100` / `10` | lumberjack 按大小轮转 |
| `GB_ADMIN_TOKEN` | `admin.token` | `/metrics`、`/admin/log/level` 的 Bearer 鉴权；为空不鉴权 |
| `GB_ETCD_URL` | `etcd.url` | 逗号分隔多端点；为空不启用 etcd |
| `GB_LOGIN_DB_HTTP_ADDR` | 从端口表推导 `:20100` | Go login 转发 `/api/login` 的上游 |
| `SVC_NATS_URL` | `nats://127.0.0.1:4222` | 仅 `nats.url` 缺失时兜底 |
| `SVC_HTTP_ADDR` | `:8080` | **仅纯 env 回退模式生效**；有 config.yml 时被忽略 |

日志段、admin token、etcd URL 均与 C++ 共用 `config.yml`，`SVC_*` 只是可选覆盖。
改 `.env` / `config.yml` 后**必须重启进程**（只有 Lua 脚本与日志级别支持运行时变更）。

### 4.3 端口公式

```
port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
```

`config.yml` 对应片段：

```yaml
port_stride: 100
port_bases:
  go_http: 18000
service_types:
  5: { name: login, kind: go, kinds: [go_http] }
  6: { name: mail,  kind: go, kinds: [go_http] }
  7: { name: chat,  kind: go, kinds: [go_http] }
instances:
  login: [1]
  mail:  [1]
  chat:  [1]
```

---

## 5. 日志、指标与管理面

### 5.1 日志

`internal/common/logging` 用 **zap + lumberjack**：结构化 JSON 单行输出、控制台/文件双写、
异步 `BufferedWriteSyncer`、按 `SVC_LOG_MAX_SIZE_MB` 轮转并保留 `SVC_LOG_MAX_FILES` 份。
对外仍是 `*slog.Logger`，业务模块通过 `deps.Log` 使用，`Controller` 持有 `AtomicLevel`。

运行时改级别（与 C++ admin 面同名端点，token 非空时需 Bearer）：

```bash
curl -s -H "Authorization: Bearer $GB_ADMIN_TOKEN" \
  http://127.0.0.1:18600/admin/log/level
curl -s -X POST -H "Authorization: Bearer $GB_ADMIN_TOKEN" \
  -H 'Content-Type: application/json' -d '{"level":"debug"}' \
  http://127.0.0.1:18600/admin/log/level
```

### 5.2 Prometheus 指标

`GET /metrics` 暴露 `gb_go_*` 指标（token 非空时需 Bearer），由 `internal/common/metrics` 注册：

| 组 | 指标 |
|---|---|
| HTTP | `gb_go_http_requests_total`、`gb_go_http_request_duration_seconds`、`gb_go_http_requests_in_flight` |
| NATS | `gb_go_nats_messages_published_total`、`gb_go_nats_calls_total`、`gb_go_nats_call_duration_seconds`、`gb_go_nats_connected` |
| etcd | `gb_go_etcd_connected`、`gb_go_etcd_connect_failures_total`、`gb_go_etcd_operations_total` |
| 运行信息 | `gb_go_build_info`、`gb_go_uptime_seconds` |

`deploy/prometheus/prometheus.yml` 已为 3 个 Go 服务配置抓取目标（18500/18600/18700），
`deploy/prometheus/alert_rules.yml` 有对应告警，看板见
`deploy/grafana/dashboards/gb_go_services.json`。C++ 侧指标仍是 `gb_*`，看板
`gb_server_overview.json` 与之对应。

### 5.3 etcd 服务发现

`GB_ETCD_URL` 非空时，`lifecycle` 用 `internal/common/etcdclient` 连接（失败只告警不阻断启动），
以 lease + KeepAlive 把本实例 HTTP 地址注册到 `/gb/services/<name>/<instance>`，
优雅退出时注销。`deps.Etcd` 注入业务模块，可继续用 `Get/Put/Delete/Watch`。

---

## 6. 与 C++ 的线协议

`gb_server` 的 `NatsManager` 会在每条 NATS 消息 body 前拼 30 字节 `gb::Meta`（`#pragma pack(1)`，小端）：

| 偏移 | 长度 | 字段 | 类型 |
|---|---|---|---|
| 0 | 1 | `mode` | `uint8`（0=Msg，1=Request，2=Response） |
| 1 | 8 | `user_unique_id` | `uint64` |
| 9 | 4 | `type` | `uint32` |
| 13 | 1 | `compress_type` | `int8` |
| 14 | 8 | `method` | `uint64` |
| 22 | 8 | `sequence` | `uint64` |

`internal/common/protocol` 的 `Wrap/Unwrap/ReplyMeta` 已对齐；`natsclient.Handle`、
`Call`、`PublishEvent` 自动处理。body 编码由接口契约决定：对接 C++ protobuf 接口时是
序列化后的 proto 字节（契约放 `res/proto/<domain>.proto`，生成物在 `go_services/protobuf/`），
纯内部接口可用 JSON。生成方式见 [protobuf/README.md](protobuf/README.md)。

---

## 7. 容器部署

`go_services/Dockerfile` 支持 `--build-arg SERVICE=login|mail|chat`，多阶段静态构建 + distroless 非 root：

```bash
cd go_services
docker build --build-arg SERVICE=login -t gbserver/login .
docker run --rm -p 18500:18500 \
  -v /path/to/res/config:/app/res/config:ro \
  gbserver/login -t 5 -i 1 -e /app/res/config/.env -r /app/res
```

mail / chat 分别用 `-t 6` / `-t 7` 与 `18600` / `18700`。
**口令/IP 只放在挂载的 `.env` 里，不进镜像**；也可以用 `file:PATH` 走 Docker secrets。

---

## 8. 排障 FAQ

| 现象 | 原因 | 处理 |
|---|---|---|
| `-t=6 与可执行文件编译的服务类型 APP_TYPE=7 不一致` | 把 chat-server 当 mail 启动 | 用对应 exe，或改 `-t` 与编译类型一致 |
| `配置校验失败: config.yml 未找到端点: app_type=6, kind=go_http` | 该类型未在 `service_types`/`instances` 登记 | 在 `config.yml` 补登记，或核对 `-t` |
| `端口是 :8080，配置像没生效` | 没找到 `config.yml`，静默回退纯 env 模式 | 显式传 `-r <res>`，看启动日志里的 `http=` |
| `端口冲突 18600 — ...` | 端口表里两个端点撞了 | 调 `port_bases` / `port_stride` / `instances` |
| `readyz` 返回 503 | NATS 未连上 | 检查 `GB_NATS_URL` / 网络；运行期断线自动重连 |
| `/metrics` 或 `/admin/log/level` 返回 401 | 配了 `admin.token` 但没带 Bearer | 请求头加 `Authorization: Bearer $GB_ADMIN_TOKEN` |
| 日志里出现 `etcd 连接失败，服务继续启动` | `GB_ETCD_URL` 不通 | 可选中间件，不影响主流程；检查地址或置空 |
| `/api/login` 返回 502/类似上游错误 | C++ `db_server` 的 `:20100` 不可达 | 先起 db_server，或覆盖 `GB_LOGIN_DB_HTTP_ADDR` |
| 启动失败: `SVC_REQUEST_TIMEOUT 必须大于 0` | duration 写错（如 `2` 而非 `2s`） | 用 Go duration 格式：`2s` / `500ms` |
| 生成目录里 `start.sh` 提示 exe 找不到 | 未编译或 `--go-bin-dir` 指错 | `go build -o bin/<svc>-server ./cmd/<svc>` 后重跑生成器 |

---

## 9. 命令速查

```bash
cd go_services
go test ./...                                   # 单测（不需要 NATS/etcd）
go vet ./...                                    # 静态检查
make build                                      # 构建全部 Go 服务（Windows 用 go build）
SVC_TEST_NATS_URL=nats://host:4222 go test ./internal/common/natsclient -run Integration -v
cd res/proto && ./proto_go.sh                    # 重新生成 go_services/protobuf/*.pb.go
python3 ../tools/gen_deploy.py --login 1 --mail 1 --chat 1 --go-bin-dir go_services/bin  # 项目根执行
```
