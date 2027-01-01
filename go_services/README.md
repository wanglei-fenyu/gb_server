# go_services/ — Go 侧服务（login / mail / chat + 自测机器人）

一句话：**这里的每个服务都是一个独立可执行程序，和 C++ 服务共用一套 APP_TYPE、端口公式、启动参数和管理面**；
所有 Go 服务共用一个 `go.mod`，公共能力放在 `internal/common/`，业务放 `internal/modules/<名字>/`，`cmd/<名字>/main.go` 只是薄入口。

目前有 4 个程序：

| 程序 | APP_TYPE | 做什么 | 端口（实例 1） |
|---|---|---|---|
| `login-server` | 5 | 登录/注册 HTTP 入口：`POST /api/register`、`POST /api/login`；走 NATS 找 db 校验、让 game 记录玩家、选同组 gateway | 18500 |
| `mail-server` | 6 | 邮件：HTTP 入口 + NATS 订阅处理 | 18600 |
| `chat-server` | 7 | 聊天：HTTP 入口 + NATS 订阅处理 | 18700 |
| `robot` | — | 可配置用例链的自测/压测机器人（客户端，不监听端口、不注册 etcd），按 `resource/config/robot.yml` 执行 | — |

> 登录链路：`login` 收到登录请求 → NATS `auth.login` 调 db 校验密码 → `player.route.pick` 选组/选 game/gateway →
> `game.<组>.<实例>.player.login` 让 game 记录玩家 → 把 `gateway` 地址、`token` 等返回给客户端。

## 目录长什么样

| 路径 | 内容 |
|---|---|
| `cmd/<名字>/main.go` | 薄入口，一行调用 `lifecycle.Run(appconst.AppXxx, xxx.New)` |
| `internal/modules/<名字>/` | 业务：`Name()`、NATS 处理器、HTTP 路由、业务逻辑 |
| `internal/common/` | 公共层，不写业务：配置、协议、NATS 客户端、日志、指标、HTTP 中间件、etcd 注册、生命周期 |
| `protobuf/` | 由 `resource/proto/<domain>/*.proto` 生成的 `*.pb.go`（单一 `msgpb` 包，勿手改，生成命令见 [protobuf/README.md](protobuf/README.md)） |
| `bin/` | 编译产物：`login-server`、`mail-server`、`chat-server`、`robot`（Windows 带 `.exe`） |

`internal/common/` 里几个关键包：`config`（读 `.env` + `config.yml`，按 app_type 查端口）、`protocol`（30 字节 `Meta` + protobuf）、
`tcpframe`（24 字节帧头 + `Meta` + body，和 C++ 的 `MessageStream` 对齐）、`natsclient`（连接/重连/Handle/Call/PublishEvent）、
`msgids`（`message_ids.yml` 的编号与 subject 视图）、`httpapi`（`/healthz` `/readyz` `/metrics` `/admin/log/level`）、
`logging`（zap + lumberjack）、`metrics`（`gb_go_*`）、`etcdclient`（lease 注册，契约与 C++ 共用）、`lifecycle`（启动顺序与优雅退出）。

## 怎么编译、启动

```bash
cd go_services
make build            # 构建全部（Windows 没有 make 就用下面的 go build）
```
```bash
# 等价写法
cd go_services
go build -trimpath -o bin/login-server ./cmd/login
go build -trimpath -o bin/mail-server  ./cmd/mail
go build -trimpath -o bin/chat-server  ./cmd/chat
go build -trimpath -o bin/robot        ./cmd/robot
```

启动参数和 C++ 完全一致：`-t <APP_TYPE> -i <实例号> -e <resource/config/.env> -r <res 目录>`。
日常直接用根目录脚本（`quick_start.sh` / `start_all.sh` / `start_process.sh -s login`）一起拉起即可，不用手敲。

```bash
# 手动起一个看看
./bin/login-server -t 5 -i 1 -e ../resource/config/.env -r ../resource
curl -i http://127.0.0.1:18500/healthz
curl -i http://127.0.0.1:18500/readyz          # NATS 连上才是 200
curl -s http://127.0.0.1:18600/metrics -H "Authorization: Bearer $GB_ADMIN_TOKEN" | grep '^gb_go_'
```

端口公式和 C++ 共用：`port_bases[kind] + app_type * port_stride + (instance_id - 1)`，所以
login=18000+5*100=18500、mail=18600、chat=18700；2 号实例就是 +1。
更多参数、配置项、容器部署、排障见 [使用手册 USAGE.md](USAGE.md)。

## 和 C++ 的对齐关系

| 能力 | Go 实现 | C++ 对应 |
|---|---|---|
| 配置与端口 | `internal/common/config`（`.env` + `config.yml`） | `cpp_services/runtime/app/types.h`、`cpp_services/base/misc/config_loader.*` |
| 日志 | `logging`：zap + lumberjack，同上路径规则 | `cpp_services/base/log/` |
| 改日志级别 | `GET/POST /admin/log/level` | admin 端口同名端点 |
| 指标 | `metrics`：`gb_go_http_*` / `gb_go_nats_*` / `gb_go_etcd_*` / `gb_go_build_info`，挂在业务端口 `/metrics` | `cpp_services/base/observability/metrics.*`（`gb_*`，独立 admin 端口） |
| 探针 | `/healthz` `/readyz` | `/healthz` `/livez` `/readyz` |
| 服务发现 | `etcdclient`：lease + KeepAlive，9 字段 `ServiceInstance` JSON | `cpp_services/component/middleware/etcd/service_registry.*` |
| 线协议 | `protocol` + `tcpframe` | `cpp_services/component/net/io/message_meta.h`、`message_stream` |

`/metrics` 与 `/admin/log/level` 始终要求 `Authorization: Bearer <token>`；`admin.token`（`GB_ADMIN_TOKEN`）必须非空且至少 16 字符，否则启动校验失败（与 C++ 侧一致，不再空 token 免鉴权）。
`GB_ETCD_URL` 为空不启用 etcd；连不上只告警，不阻断启动。
浏览器/看板里 Go 指标由 Prometheus 的 `gb_go` job 抓取（18500/18600/18700），看板是 `gb_go_services.json`。

## 通信方式

| 场景 | 通道 | 谁调用 |
|---|---|---|
| 同步命令（登录校验、选路由、发货） | NATS 请求/应答 | `nc.Call` ↔ C++ `NatsManager::Request` |
| 异步通知（发出、回执） | NATS 发布/订阅 | `PublishEvent` ↔ `NatsManager::Publish` |
| 第三方回调 / 后台 API | HTTP | Go 模块自己注册路由（不经过 C++） |
| 内部诊断 | HTTP | `/healthz`、`/readyz`、`/metrics` |

**关键点**：C++ 的 NATS 消息在 body 前拼固定 30 字节 `gb::Meta`，Go 侧 `natsclient` 已自动封包/解包，
写业务时直接用 `Msg` / protobuf 即可，不用关心这 30 字节（字段布局见 [USAGE.md](USAGE.md) 第 6 节）。

## 什么时候放 Go、什么时候不放

| 适合 | 不适合 |
|---|---|
| 对接第三方渠道（支付、短信、推送、邮件、实名），SDK 和密钥都在对方生态里 | 游戏核心逻辑、帧循环、场景/实体管理（留在 C++) |
| 需要 HTTP 回调、对账定时任务、运营后台 API、客户端登录入口 | 需要和 C++ Worker 共享内存、要求极低延迟（<1ms）的热路径 |
| 团队更熟 Go 或只有 Go 版库的服务 | 已有 C++ 中间件封装能直接覆盖的内部逻辑 |

C++ 做游戏玩法与转发，Go 做外部业务与渠道集成；两边只通过 NATS 消息和少量 HTTP 交互，不共享数据库表。

## 新增一个 Go 服务（以 pay 为例）

1. 登记类型：`cpp_services/runtime/app/types.h` 加 `APP_PAY = 8`（同步 `AppTypeMgr::_names` 和 `APP_MAX`），
   `internal/common/appconst/app_type.go` 加 `AppPay = 8`；
   `resource/config/config.yml` 的 `service_types` / `instances` 增加 `8: { name: pay, kind: go, kinds: [go_http] }` 与 `pay: [1]`；
   部署目录 `tools/services.json` 增加 `pay` 条目（`tools/gen_deploy.py` 从中加载 `SERVICES` / `ORDER` / `START_ORDER`，端口 18000+8*100=18800）。
2. 写业务：复制 `internal/modules/mail` 为 `internal/modules/pay`，改 subject、`Name()`、NATS 处理器、HTTP 路由；
   protobuf 契约放 `resource/proto/pay/pay.proto`（记得 `go_package` 与 `resource/config/message_ids.yml` 同步）。
3. 加薄入口：`cmd/pay/main.go` 调 `lifecycle.Run(appconst.AppPay, pay.New)`；
   `Makefile` 的 `SERVICES` 和 `Dockerfile` 的 `ARG SERVICE` 支持新名字。
4. 构建与监控：`go build -trimpath -o bin/pay-server ./cmd/pay`；
   `deploy/prometheus/prometheus.yml` 补一个 target（18800）；`gen_deploy.py --pay 1 --go-bin-dir go_services/bin`。

`internal/common` 一行都不用改：启动流程、日志轮转、指标、etcd 注册、探针、NATS 重连、配置校验和优雅退出自动复用。

新服务必须满足：配置只来自环境变量 / `.env` / `config.yml` 且启动时校验；NATS/HTTP 客户端自动重连且 `/readyz` 反映真实状态；
收到 SIGINT/SIGTERM 先停 HTTP 再排空 NATS、注销 etcd；对外接口幂等（以业务单号建唯一约束）；密钥只放环境变量或密钥管理，不进镜像。

## 相关文档

- [使用手册 USAGE.md](USAGE.md)：参数、配置项、日志/指标、排障、自测机器人
- [go protobuf 生成物](protobuf/README.md)、[C++ protobuf](../cpp_services/protobuf/README.md)
- [部署指南](../docs/DEPLOY_GUIDE.md)、[监控配置](../deploy/prometheus/README.md)、[配置说明](../resource/config/README.md)
