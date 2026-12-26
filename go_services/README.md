# go_services/ — Go 侧独立服务

> 📖 项目手册总索引：[docs/README.md](../docs/README.md)；使用手册：[USAGE.md](USAGE.md)。

C++ 服务器（`server/`、`src/`）之外的独立 Go 服务放在这里。**所有 Go 服务共用一个 go.mod**，
公共能力沉淀在 `internal/common/`，每个业务服务是 `internal/modules/<name>/` + `cmd/<name>/main.go` 薄入口，
各自编译为独立可执行文件，与 C++ 侧共用同一套 APP_TYPE、端口表、启动参数与管理面。

```
go_services/
├── go.mod / go.sum           # 单一 module: gbserver/go_services
├── Makefile / Dockerfile     # 全部服务构建与镜像（--build-arg SERVICE=login|mail|chat）
├── bin/                      # login-server(.exe)、mail-server(.exe)、chat-server(.exe)、robot(.exe)
├── protobuf/                 # res/proto/*.proto 生成的 Go 代码（msg.pb.go，勿手改）
├── cmd/
│   ├── login/main.go         # 薄入口：lifecycle.Run(appconst.AppLogin, login.New)
│   ├── mail/main.go          # 薄入口：lifecycle.Run(appconst.AppMail, mail.New)
│   ├── chat/main.go          # 薄入口：lifecycle.Run(appconst.AppChat, chat.New)
│   └── robot/main.go         # 自测机器人入口（客户端，不监听 HTTP / 不注册 etcd）
└── internal/
    ├── common/               # 公共层（所有服务共享，不写业务）
    │   ├── appconst/         # 与 C++ src/app/types.h 对齐的 APP_TYPE 常量
    │   ├── config/           # .env + config.yml、按 app_type 查端口表（含单测）
    │   ├── protocol/         # 30 字节 gb::Meta 线协议（含单测 + protobuf 互操作测试）
    │   ├── tcpframe/         # TCP 帧：24B MessageHeader + 30B Meta + body（含单测）
    │   ├── msgids/            # message_ids.yml 视图：编号常量、段位、黑名单、subject
    │   ├── natsclient/       # 连接/重连、Handle、Call、PublishEvent（含集成测试 + 埋点）
    │   ├── httpapi/          # /healthz、/readyz、请求日志、panic 恢复、JSON 辅助、
    │   │                     #   /admin/log/level（运行时改日志级别）、HTTP 指标中间件
    │   ├── logging/          # zap + lumberjack 结构化日志、slog 兼容层、AtomicLevel
    │   ├── metrics/          # Prometheus gb_go_* 指标注册表与 /metrics Handler
    │   ├── etcdclient/       # clientv3 封装：Get/Put/Delete/Watch/Lease/Register；
    │   │                     #   registry.go 定义与 C++ 共用的结构化注册契约
    │   ├── module/           # Module 接口与 Deps 依赖注入（Log/Config/Nats/Etcd/HTTP）
    │   └── lifecycle/        # 统一启动、参数解析、日志/指标/etcd 装配、优雅退出
    └── modules/
        ├── login/            # APP_LOGIN=5：/api/register + /api/login，NATS 串 db 与 game
        ├── mail/             # APP_MAIL=6：subject、业务、HTTP/webhook
        ├── chat/             # APP_CHAT=7：subject、业务、HTTP
        └── robot/            # 全链路自测（注册→登录→gate→game，HTTP/TCP 可注入）
```

## 统一的 APP_TYPE 与端口槽位

与 C++ `src/app/types.h` 一致，`APP_TYPE` 是连续枚举，数值直接作为端口分块槽位：

```cpp
APP_None = 0, APP_DB = 1, APP_GAME = 2, APP_SCENE = 3,
APP_GATEWAY = 4, APP_LOGIN = 5, APP_MAIL = 6, APP_CHAT = 7, APP_MAX = APP_CHAT
```

```
port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
```

C++ 与 Go 服务启动参数完全统一：`-t <APP_TYPE> -i <实例号> -e <.env> -r <res>`。
`SVC_NAME` 默认取 `service_types.<app_type>.name`，`SVC_NATS_QUEUE` 默认 `<name>-svc`，
不同服务不会共用队列组，也不会撞端口；`-t` 与可执行文件编译期类型不一致会 fail-fast。

| 服务 | APP_TYPE | 可执行文件 | 默认端口（实例 1） |
|---|---|---|---|
| db | 1 | `db_server` | tcp 11100 / http 20100 / admin 30100 |
| game | 2 | `game_server` | tcp 11200 / admin 30200 |
| scene | 3 | `scene_server` | tcp 11300 / admin 30300 |
| gateway | 4 | `gateway_server` | tcp 11400 / admin 30400 |
| login | 5 | `go_services/bin/login-server` | go_http 18500 |
| mail | 6 | `go_services/bin/mail-server` | go_http 18600 |
| chat | 7 | `go_services/bin/chat-server` | go_http 18700 |

## 公共能力（与 C++ 对齐）

| 能力 | Go 实现 | 对齐的 C++ 侧 |
|---|---|---|
| 日志库 | `logging`：zap core + lumberjack 按大小轮转、异步 BufferedWriteSyncer、`slog` 兼容层、`AtomicLevel` | `src/log/`（按大小轮转，同构日志路径规则） |
| 运行时改级别 | `GET/POST /admin/log/level`（Bearer `admin.token`） | C++ admin 面同名端点 |
| 指标 | `metrics`：`gb_go_http_*` / `gb_go_nats_*` / `gb_go_etcd_*` / `gb_go_build_info` / `gb_go_uptime_seconds`，`GET /metrics` | `gb_*`（`src/observability/`） |
| 抓取与看板 | `deploy/prometheus/prometheus.yml` + `alert_rules.yml`、`deploy/grafana/dashboards/gb_go_services.json` | `gb_server_overview.json` |
| 服务发现 | `etcdclient`：lease + KeepAlive、结构化 `ServiceInstance` JSON 写入 `/gb/services/<name>/<instance>`（分组时加 `/gb/groups/<group>/...`）、Watch | `src/middleware/etcd/service_registry.*`（`GbServiceInstance`，9 字段同构） |
| 协议契约 | `protobuf/msg.pb.go` + `internal/common/protocol`（30B `Meta`） | `protobuf/*.pb.{h,cc}`、`gb::Meta` |

`/metrics` 与 `/admin/log/level` 在 `admin.token` 非空时要求 `Authorization: Bearer <token>`，
与 C++ admin 面共用 `res/config/.env` 的 `GB_ADMIN_TOKEN`。etcd 为可选中间件：
`GB_ETCD_URL` 为空时不启用，连接失败只告警、不阻断启动。

## 什么时候放这里

| 适合放 Go 服务 | 不适合放这里 |
|---|---|
| 对接第三方渠道（支付、短信、推送、邮件、实名）——SDK 与密钥都在渠道方生态里 | 游戏核心逻辑、帧循环、实体/场景管理（留在 C++） |
| 需要 HTTP 回调入口（webhook）、对账定时任务、运营后台 API、客户端登录 HTTP 入口 | 已有 C++ 中间件封装（Redis/PG/NATS 等）能直接覆盖的内部逻辑 |
| 团队更熟 Go / 生态库只有 Go 版的服务 | 需要和 C++ worker 共享内存或低延迟（<1ms）的热路径 |

C++ 客户端负责游戏逻辑与发货，Go 服务负责外部业务与渠道集成；两边只通过 NATS
消息和（少量）HTTP 调用交互，不共享数据库表。典型例子：Go `login-server` 收到
`POST /api/login` 后走 NATS，由 `db_server` 校验密码并选组，再让选中的 game 记录玩家、
选同组 gateway，响应里的 `data.gateway`（客户端应连的网关 TCP 地址）原样返回给客户端。

## 与 C++ 的通信方式

| 场景 | 通道 | C++ 侧用法 | Go 侧用法 |
|---|---|---|---|
| 同步命令（发信、下单、查单） | NATS Request/Reply | `NatsManager::Request<T>` | `nc.Handle` + `nc.Call` |
| 异步通知（发送成功、退款） | NATS Publish/Subscribe | `NatsManager::Publish` / `Subscribe` | `PublishEvent` / `Handle` |
| 第三方回调 / 后台接口 | HTTP | 不经过 C++（渠道直连 Go） | 模块在 `deps.HTTP.Mux()` 注册 `/api/v1/webhook/{channel}` |
| 登录校验 | NATS | `gb.auth.login` / `gb.player.route.pick` / `game.player.login` | `login` 模块用 `nc.Call` 串起来 |
| 内部诊断 | HTTP | 运维/探活 | `/healthz`、`/readyz`、`/metrics` |

**关键约束**：C++ 的 `NatsManager` 在每条 NATS 消息前都会拼一个 30 字节的 `gb::Meta`
（`#pragma pack(1)`）。Go 侧必须用 `internal/common/protocol` 的 `Wrap/Unwrap` 处理，
`natsclient` 已自动封包/解包，业务侧无需关心。布局见 [USAGE.md](USAGE.md)。

## 新增一个 Go 服务（例如支付 pay）

1. **登记类型**：在 `src/app/types.h` 增加 `APP_PAY = 8`（同步 `AppTypeMgr::_names`、`APP_MAX`）、
   `go_services/internal/common/appconst/app_type.go` 增加 `AppPay = 8`；
   `res/config/config.yml` 的 `service_types` 与 `instances` 增加
   `8: { name: pay, kind: go, kinds: [go_http] }` / `pay: [1]`；
   `tools/gen_deploy.py` 的 `SERVICES`/`ORDER`/`START_ORDER` 增加 `pay`（app_type=8, exe=`pay-server`）。
2. **写业务模块**：复制 `internal/modules/mail` 为 `internal/modules/pay`，改 subject、
   `Name()`、NATS 处理器与 HTTP 路由；契约放 `res/proto/pay.proto`（记得写 `go_package`）。
3. **加薄入口**：`cmd/pay/main.go` 调用 `lifecycle.Run(appconst.AppPay, pay.New)`；
   `go_services/Makefile` 的 `SERVICES` 与 `Dockerfile` 的 `ARG SERVICE` 支持新服务。
4. **构建与部署**：`go build -o bin/pay-server.exe ./cmd/pay`，
   `python tools/gen_deploy.py --pay 1 --go-bin-dir go_services/bin`；
   在 `deploy/prometheus/prometheus.yml` 补抓取目标（端口 `18000 + 8*100 = 18800`）。

`internal/common` 一行都不用改，启动流程、日志轮转、指标埋点、etcd 注册、
探针、NATS 重连、配置校验与优雅退出自动复用。

## 通用要求（新服务必须满足）

- 配置只来自环境变量 / `.env` / `config.yml`，启动时集中校验，非法配置直接退出非 0。
- NATS/HTTP 客户端必须带自动重连；`/readyz` 反映依赖真实状态。
- 收到退出信号（SIGINT/SIGTERM）先停 HTTP 再排空 NATS，注销 etcd 注册，日志输出结构化 JSON。
- 对外接口幂等：付款/发货类操作以业务单号建唯一约束，重复消息/回调直接返回成功。
- 渠道密钥、数据库口令只放环境变量或密钥管理，不入库、不进镜像。

## 相关文档

- [使用手册](USAGE.md)、[Go protobuf 生成物](protobuf/README.md)
- [C++ protobuf 生成代码](../protobuf/README.md)、[部署指南](../docs/DEPLOY_GUIDE.md)
- [监控配置](../deploy/prometheus/README.md)、[配置说明](../res/config/README.md)
