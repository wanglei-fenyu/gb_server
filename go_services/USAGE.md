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
`resource/config/config.yml` 计算；有 `-r` 时取 `<resource>/config/config.yml`，否则向上最多 6 层查找。
找不到 config.yml 时回退纯环境变量模式（端口由 `SVC_HTTP_ADDR` 决定，仅适合本地调试）。

启动流程固定：加载并校验配置 → 初始化 zap/lumberjack 日志 + `gb_go_*` 指标注册表 → 连 NATS
→（可选）连 etcd 并注册本实例 → 初始化业务模块（注册处理器/路由）→ 监听 HTTP → 优雅退出。

---

## 1. 前置条件

| 项 | 要求 | 怎么检查 |
|---|---|---|
| Go | 1.26+（`nats.go v1.56` 要求） | `go version` |
| NATS | 有一个可达的 NATS 服务 | `GB_NATS_URL` 所指地址可达 |
| 配置 | 根 `resource/config/.env` 已按 `.env.example` 填好 | `ls resource/config/.env` |
| 工具 | `curl` | `curl --version` |

> 只跑单元测试不需要 NATS / etcd：`cd go_services && go test ./...`。
> Go `login` 不再 HTTP 转发 db：注册 / 校验 / 选址 / 玩家登录全部走 NATS，需要 NATS 与
> C++ `db_server`、`game_server` 就绪（详见第 10 节「全链路自测机器人」）。

---

## 2. 构建与本地运行

在项目根目录执行：

```bash
cd go_services
make build                      # Linux / macOS / 有 make 的 Windows 环境
# Windows 没有 make 时逐条构建（产物在 bin/，加 .exe 后缀）
go build -trimpath -o bin/login-server ./cmd/login
go build -trimpath -o bin/mail-server  ./cmd/mail
go build -trimpath -o bin/chat-server  ./cmd/chat
go build -trimpath -o bin/robot        ./cmd/robot    # 全链路自测机器人（可选）

# 手动启动（平时直接用根目录的 quick_start.sh / start_all.sh 即可）
./bin/login-server -t 5 -i 1 -e ../../resource/config/.env -r ../../resource
./bin/mail-server  -t 6 -i 1 -e ../../resource/config/.env -r ../../resource
./bin/chat-server  -t 7 -i 1 -e ../../resource/config/.env -r ../../resource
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
`/api/login` 返回
`{"code":0,"msg":"ok","data":{"player_id":...,"token":"...","gateway":"<同组网关 TCP 地址>","group":1,"game_instance":1,"epoch":7,"expires_in":86400}}`。
登录链路：login → db(`auth.login`) → db(`player.route.pick`) →
game(`game.<g>.<i>.player.login`) → 返回该 game 同组的 gate 地址；
`/api/register` 走 db(`auth.register`)。

### 登录/注册限流

Go login 在进程内按固定窗口限流，阈值在 [resource/config/config.yml](../resource/config/config.yml) 的
`login.rate_limit` 配置，默认与历史行为一致：

| 配置 | 默认 | 含义 | 环境变量覆盖 |
|---|---|---|---|
| `login_ip.max` / `window` | 30 / 1m | 同 IP 登录尝试 | `SVC_LOGIN_IP_LIMIT` / `SVC_LOGIN_IP_WINDOW` |
| `login_user.max` / `window` | 10 / 1m | 同用户名登录尝试 | `SVC_LOGIN_USER_LIMIT` / `SVC_LOGIN_USER_WINDOW` |
| `register_ip.max` / `window` | 10 / 1m | 同 IP 注册尝试 | `SVC_REGISTER_IP_LIMIT` / `SVC_REGISTER_IP_WINDOW` |

`max: 0` 表示关闭对应维度限流；`window` 必须大于 0。限流计数是**每个 login 进程独立**的，
N 个 login 实例时同 IP 的总名额约为 N × 配置值；需要严格全局额度时应在统一入口做集中限流。

---

## 3. 三种启动方式（按场景选）

### A. 本地最快：纯环境变量模式

不接 `config.yml`（从一个不含 `resource/config/config.yml` 的目录启动），回退纯 env 模式：

```bash
SVC_NATS_URL=nats://127.0.0.1:4222 SVC_HTTP_ADDR=127.0.0.1:18080 \
  go run ./cmd/mail -t 6
```

适合临时调接口；**不适合生产**，因为端口不走统一端口表，也没有端口冲突校验。

### B. 接根配置（推荐，与 C++ 一致）

见第 2 节。`-r` 指向项目根 `res`，`-e` 指向 `resource/config/.env`，`-t` 决定端口块、服务名与 NATS 队列组。

### C. 多实例 / 生产：部署生成器

```bash
# 在项目根目录执行；生成 login1/、mail1/、chat1/、chat2/ 及一键启停脚本
python tools/gen_deploy.py --login 1 --mail 1 --chat 2 --platform linux \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin --out deploy_prod --force

./deploy_prod/start_all.sh
```

生成器会重写 `deploy_prod/resource/config/config.yml` 的 `instances:` 段、写共用 `resource/config/.env`、
为每个实例写专属 `.env`，并生成启动脚本（统一 `-t <APP_TYPE> -i <实例号> -e <.env> -r <resource>`）。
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
| `SVC_LOG_DIR` / `SVC_LOG_CONSOLE` / `SVC_LOG_ASYNC` | `logs` / `true` / `true` | 日志根目录、控制台双写、异步刷盘 |
| `GB_LOG_ROOT` / `GB_LOG_STAMP` | 未设置 | 覆盖日志根目录、指定日志文件名里的时间戳（`YYYYMMDD_HHMMSS`）；`GB_LOG_ROOT` 优先于 `SVC_LOG_DIR` |
| `SVC_LOG_MAX_SIZE_MB` / `SVC_LOG_MAX_FILES` | `100` / `10` | lumberjack 按大小轮转 |
| `GB_ADMIN_TOKEN` | `admin.token` | `/metrics`、`/admin/log/level` 的 Bearer 鉴权；**必填**，非空且 ≥16 字符，否则启动失败（与 C++ 一致） |
| `GB_ETCD_URL` | `etcd.url` | 逗号分隔多端点；为空不启用 etcd |
| `GB_ADVERTISE_IP` | `config.yml` 的 `advertise_ip` | etcd 服务注册地址；通配地址回退 `127.0.0.1`（C++ 侧则直接 fail-fast） |
| `SVC_NATS_URL` | `nats://127.0.0.1:4222` | 仅 `nats.url` 缺失时兜底 |
| `SVC_HTTP_ADDR` | `:8080` | **仅纯 env 回退模式生效**；有 config.yml 时被忽略 |

日志段、admin token、etcd URL 均与 C++ 共用 `config.yml`，`SVC_*` 只是可选覆盖。
改 `.env` / `config.yml` 后**必须重启进程**（只有 Lua 脚本与日志级别支持运行时变更）。

日志写成 `<日志根>/<服务名>/<服务名><实例号>_<YYYYMMDD_HHMMSS>.log`，和 C++ 同一套命名。
`SVC_LOG_DIR` / `log.dir` 写相对路径时按 `config.yml` 位置（`<根>/resource/config/config.yml`）
向上推出项目根再拼；纯环境变量模式没有 config.yml，就按当前目录解析。绝对路径原样使用。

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
以 lease + KeepAlive 注册本实例，优雅退出时注销。

注册契约与 C++ `cpp_services/component/middleware/etcd/service_registry.*` 共用（`etcdclient/registry.go`）：
value 是 10 字段 `ServiceInstance` JSON —— `service / app_type / instance / group /
tcp_addr / http_addr / admin_addr / load / capacity / weight`，两侧都写出全部字段（不省略空值），
任一侧都能解码另一侧写出的值。键：主键 `/<cluster>/services/<name>/<instance>` 必有；
`group >= 0` 时附加 `/<cluster>/groups/<group>/<name>/<instance>`；`group < 0`（未分组，
如 Go 服务 login/mail/chat 和 C++ 的 scene）不写组键，避免 `/<cluster>/groups/-1/...` 脏键。

两侧填字段的规则一样：地址都写成 `<advertise_ip>:<port>`，不带 scheme；按
`service_types.kinds` 填 `tcp_addr / http_addr / admin_addr`，服务类型没声明的端点留空串。
`group` 来自启动参数 `-g <组号>`（只有 C++ 的 game / gateway 生效，Go 服务固定 -1）；
`weight` 来自 `-w <权重>`，只有 game 填（其余服务填 0），db 把在线 game 的 `weight` 按组相加作为组权重；
`capacity` 只有 game 填 `capacity_per_game`，其他服务是 0；`load` 目前也只有 game 上报。`config.yml`
里不再有 `groups:` 段。
Go 服务没有单独的 admin 端口，管理端点挂在 `go_http` 上，所以 `admin_addr` 和 `http_addr` 值相同。

旧版本那种直接写 URL 字符串的注册值已经不用了，login / mail / chat 也都通过
`RegisterInstance` 写 9 字段 JSON。如果在 etcd 里看到某个键还是 `http://...` 字符串，
说明跑的是旧编译产物，重新 `go build` 即可。`deps.Etcd` 仍然注入给业务模块，
可以用 `Get/Put/Delete/Watch`。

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
`HandleDispatcher`、`Call`、`PublishEvent` 自动处理。一个 subject 承载多种消息时用
`NewDispatcher()` + `Register(msgids.TypeXxx, handler)` 按 `meta.Type` 二次分发，
HTTP 入口仍按路径注册、调 `Call` 时带上对应消息编号（不要传 0）。
body 编码由接口契约决定：对接 C++ protobuf 接口时是
序列化后的 proto 字节（契约放 `resource/proto/<domain>.proto`，生成物在 `go_services/protobuf/`），
纯内部接口可用 JSON。生成方式见 [protobuf/README.md](protobuf/README.md)。

---

## 7. 容器部署

`go_services/Dockerfile` 支持 `--build-arg SERVICE=login|mail|chat`，多阶段静态构建 + distroless 非 root：

```bash
cd go_services
docker build --build-arg SERVICE=login -t gbserver/login .
docker run --rm -p 18500:18500 \
  -v /path/to/resource/config:/app/resource/config:ro \
  gbserver/login -t 5 -i 1 -e /app/resource/config/.env -r /app/resource
```

mail / chat 分别用 `-t 6` / `-t 7` 与 `18600` / `18700`。
**口令/IP 只放在挂载的 `.env` 里，不进镜像**；也可以用 `file:PATH` 走 Docker secrets。

---

## 8. 排障 FAQ

| 现象 | 原因 | 处理 |
|---|---|---|
| `-t=6 与可执行文件编译的服务类型 APP_TYPE=7 不一致` | 把 chat-server 当 mail 启动 | 用对应 exe，或改 `-t` 与编译类型一致 |
| `配置校验失败: config.yml 未找到端点: app_type=6, kind=go_http` | 该类型未在 `service_types`/`instances` 登记 | 在 `config.yml` 补登记，或核对 `-t` |
| `端口是 :8080，配置像没生效` | 没找到 `config.yml`，静默回退纯 env 模式 | 显式传 `-r <resource>`，看启动日志里的 `http=` |
| `端口冲突 18600 — ...` | 端口表里两个端点撞了 | 调 `port_bases` / `port_stride` / `instances` |
| `readyz` 返回 503 | NATS 未连上 | 检查 `GB_NATS_URL` / 网络；运行期断线自动重连 |
| `/metrics` 或 `/admin/log/level` 返回 401 | 配了 `admin.token` 但没带 Bearer | 请求头加 `Authorization: Bearer $GB_ADMIN_TOKEN` |
| 日志里出现 `etcd 连接失败，服务继续启动` | `GB_ETCD_URL` 不通 | 可选中间件，不影响主流程；检查地址或置空 |
| `/api/login` 返回 502 / 503 / 504 | NATS 未连上，或 db / 目标 game 未订阅对应 subject | 先起 NATS + `db_server` + `game_server`；看 `gb_go_nats_call_duration_seconds` 与 login 日志 |
| 启动失败: `SVC_REQUEST_TIMEOUT 必须大于 0` | duration 写错（如 `2` 而非 `2s`） | 用 Go duration 格式：`2s` / `500ms` |
| C++ 启动失败: `advertise_ip 不能是通配地址` | `GB_ADVERTISE_IP` 没填或填了 `0.0.0.0` | 填本机真实可达 IP；`GB_BIND_IP` 仍可保持 `0.0.0.0` |
| 生成目录里 `start.sh` 提示 exe 找不到 | 未编译或 `--go-bin-dir` 指错 | `go build -o bin/<svc>-server ./cmd/<svc>` 后重跑生成器 |

---

## 9. 命令速查

```bash
cd go_services
go test ./...                                   # 单测（不需要 NATS/etcd）
go vet ./...                                    # 静态检查
make build                                      # 构建全部 Go 服务（Windows 无 make 用 go build，见第 2 节）
SVC_TEST_NATS_URL=nats://host:4222 go test ./internal/common/natsclient -run Integration -v
cd resource/proto && ./proto_go.sh                    # 重新生成 go_services/protobuf/*.pb.go
python3 ../tools/gen_deploy.py --login 1 --mail 1 --chat 1 --go-bin-dir go_services/bin  # 项目根执行
```

---

## 10. 全链路自测 / 压测机器人

`cmd/robot` 与 `internal/modules/robot` 与其他 Go 服务同构（复用 `common/msgids`、
`common/protocol`、`common/tcpframe`），区别只是**主动发起请求的客户端**：不监听 HTTP、不注册 etcd，
按 `resource/config/robot.yml` 的用例编号数组执行，成功打印 `PASS` 并返回 0，适合 CI / 本地一键自测与压测。

```bash
# 先启动整套服务（项目根）
start_all.bat                       # Windows；Linux 用 ./start_all.sh

# 查看已注册用例 / 校验执行计划（不发网络请求）
start_robot.bat -list
start_robot.bat -dry-run -cases 1,2,3,4,5,6

# 默认 smoke 计划（按 robot.yml 的 target.login_url；传 -i ID 或 -login URL 才覆盖）
start_robot.bat                     # Linux 用 ./start_robot.sh

# 覆盖用例、账号、并发与时长
start_robot.bat -cases 5 -concurrency 50 -duration 60s -u robot -p robot_pass
# 或直接
go_services/bin/robot -login http://127.0.0.1:18500 -config resource/config/robot.yml -cases @gate_echo
```

### 用例编号与扩展

用例是**可组合的步骤**，同一个虚拟用户按 `run.cases` 数组顺序在同一 Session 上执行；
编号只增不复用，用例声明 `requires` 后，配置只写后续步骤也会自动补齐前置步骤。

| 编号 | 名称 | requires | 说明 |
|---|---|---|---|
| 1 | `register` | — | `POST /api/register`，409 视为幂等成功（`strict: true` 可改为失败） |
| 2 | `login` | 1 | `POST /api/login` → db 登录/选址 → game 玩家登录，拿到 gate 地址 |
| 3 | `connect_gate` | 2 | TCP 连 gate（帧格式与 C++ `gb::MessageStream` 一致） |
| 4 | `heartbeat` | 3 | 协议层 ping / pong 校验时间戳 |
| 5 | `client_echo` | 3 | `ClientMessage(40001)` → `EchoMessage(40002)`，条数/包体可配 |
| 6 | `disconnect` | 3 | 主动断连，触发 game/scene 离线通知 |
| 7 | `enter_scene` | 3 | `EnterSceneReq(40003)` 经 gate 转 game → `EnterSceneResp(40004)`，校验 `kcp_addr`；`cases_params[7].slice_id` 不配时按 VU 号取片 |
| 8 | `connect_scene` | 7 | 用下发的 `kcp_addr` 建裸 KCP 连接直连 scene（不经 gate） |
| 9 | `scene_enter` | 8 | 直连首包 `SceneClientMessage(op=0, scene_id=slice_id)` → `SceneReply(entered)` |
| 10 | `scene_action` | 9 | 片内动作广播，校验 `payload` 原样回包 |
| 11 | `scene_leave` | 9 | `op=1` 离开片并关闭 KCP，scene 删除玩家实体路由 |
| 12 | `player_data_get` | 3 | `PlayerDataGetReq(40005)` 经 gate 转 game → `PlayerDataGetResp(40006)`，读取 MongoDB `<cluster>_game.player_data`；同一会话刚执行过 set 时校验读回值一致 |
| 13 | `player_data_set` | 3 | `PlayerDataSetReq(40007)` → `PlayerDataSetResp(40008)`，按 `player_id` upsert 等级/经验（没有文档则创建）；`cases_params[13].level/exp` 可配，默认 5/100 |

### 场景片 KCP 直连用例（7..11）

链路：客户端 `--TCP-->` gate `--TCP-->` game 请求进入片（game 查 Redis `<cluster>:slices` 归属目录后回
scene 的 KCP 地址），客户端 `--KCP-->` scene 直连；**gate 与 scene 之间只有 NATS**，不转发这些消息。
KCP 连接上跑的帧与 TCP 同构（24B 头 + 30B Meta + protobuf），因此复用 `common/tcpframe`；
`internal/modules/robot/kcp.go` 用 `kcp-go/v5` 的裸模式（无加密/FEC，MTU 1400、nodelay(1,10,2,1)、
窗口 128/128）与 C++ `ikcp` 对齐。直连后的第一帧必须带片 ID，scene 据此查「片 ID → Worker」
全局映射表完成搬家并注册玩家实体路由。

```bash
# 本地一键实跑（需先启动整套服务；-keep-alive=false 关掉配置里的常驻模式）
go_services/bin/robot.exe -keep-alive=false -cases 1,2,3,7,8,9,10,11 \
        -iterations 2 -concurrency 5 -run-id scene_5vu
```

`cases_params[7]` 的 `slice_id` 缺省时按 VU 号分配片（VU1→片1 …），用于验证「一台 scene 托管多片」；
显式指定则所有 VU 进同一片，验证同片多玩家。`DialKCP` 可注入，单测用 `net.Pipe` 覆盖
请求/回包编解码、错误分类与依赖关系，不需要真实 UDP。

### 玩家业务数据用例（12/13）

登录后客户端经 gate 请求 game 读写 MongoDB（库 `<cluster>_game`，集合 `player_data`，`player_id` 字符串 + 唯一索引；
雪花 ID 超过 int64 也不丢精度）。集合与唯一索引不存在时 game 启动会自动创建。
`player_data_set` 是 upsert：文档不存在则创建、存在则更新 `level/exp/updated_at`。

```bash
# 先写后读并校验读回一致（robot.yml 场景 @player_data_set_get）
go_services/bin/robot.exe -config resource/config/robot.yml -keep-alive=false \
        -cases @player_data_set_get -iterations 1 -concurrency 1 -u robot_pd -p robot_pass

# 单独拉取 / 单独设置（robot.yml 场景 @player_data_get / @player_data_set）
go_services/bin/robot.exe -keep-alive=false -cases @player_data_get -iterations 1 -u robot_pd -p robot_pass
```

新增用例只需在 `internal/modules/robot/cases/` 新建文件，实现 `robot.Case`（`ID/Name/Requires/Run`）
并在 `init()` 调用 `robot.Register`；编号登记在 `cases/ids.go`，配置层、调度器与报告无需改动。
`run.cases` 可混用编号与 `@场景名`（场景定义在 `robot.yml` 的 `scenarios`）。

### 配置要点（`resource/config/robot.yml`）

- `accounts.mode`：`fixed`（列表，支持 `user:pass`）/ `range`（前缀+起止+补零）/ `file`（CSV）/ `random`；
  多机压测用 `shard_index` / `shard_total` 切分账号池，避免撞号。
- `load`：`concurrency` 并发 VU、`ramp_up` 爬坡、`iterations`/`duration` 停止条件、
  `think_time` 轮间思考时间（支持 `[min,max]`）、`qps_limit` 全局令牌桶限速。
- `on_error`：`abort_vu` / `continue` / `fail_fast`、`error_rate_stop` 错误率熔断、`retries` 重试。
- `report`：`console` 进度与分用例 P50/P95/P99/Max/错误分布，`json` 落盘报告（可用 `-run-id` 关联）。
- 命令行 `-cases` / `-u` / `-p` / `-n` / `-payload` / `-concurrency` / `-duration` / `-iterations` / `-config`
  可覆盖配置文件；找不到 `robot.yml` 时自动回退为原来的单账号全链路自测（兼容旧巡检脚本）。

### 常驻在线（一直连着 gate）

普通模式每轮结束都会 `Close()` 连接；要**长期保持在线**（观察在线人数、连接稳定性、长连接内存等），
开启 `keep_alive` 模式：每个 VU 只上线一次（注册/登录/连 gate），之后连接不关闭，
按 `ping_interval` 定时发 ping/pong（若用例链已进入场景片，同一节拍也会在 scene KCP 直连上发心跳，保持场景内活跃），可选按 `echo_interval` 发业务消息；
断线时自动重新登录并重连，直到 `load.duration` 到期或 Ctrl+C 优雅退出并输出报告。

```bash
start_robot.bat -keep-alive                                        # 无限常驻，Ctrl+C 停
start_robot.bat -keep-alive -duration 10m                          # 保持在线 10 分钟
start_robot.bat -keep-alive -cases @online -concurrency 50 \
                -ping-interval 5s -echo-interval 2s                # 50 个常驻玩家 + 定期 echo
```

对应 `robot.yml` 的 `keep_alive` 节：`enabled`、`ping_interval`（默认 5s，上限 20s）、
`echo_interval`（0=不发）、`echo_messages`（0=沿用 `cases_params[5].messages`）、
`reconnect`（默认 true）、`reconnect_delay`（默认 3s）。

> 服务端 `heartbeat.client` 为 `interval_sec: 10` / `miss: 3`（约 30s 未心跳会踢掉会话），
> 所以 `ping_interval` 必须明显小于 30s。常驻模式不允许包含用例 6 `disconnect`，
> 且会自动补齐用例 4 `heartbeat`（配了 `echo_interval` 时补齐用例 5），心跳与 echo 均计入分用例统计。

`internal/modules/robot` 的 HTTP / TCP 均可注入，单测用 `net.Pipe` 覆盖全链路、多 VU 调度与保活重连，不需要真实服务。
