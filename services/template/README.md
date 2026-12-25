# template — Go 服务模板（NATS + HTTP）

> 📖 想直接跑起来 / 查配置 / 排障：看 [使用手册 USAGE.md](USAGE.md)。
> 项目手册总索引：[docs/README.md](../../docs/README.md)。

与 gb_server C++ 服务器互通的最小可运行 Go 服务骨架：NATS 请求/事件已对齐 C++ 的
`Meta` 线协议，HTTP 层带健康检查、访问日志、panic 恢复、请求体上限与错误码映射，
可以直接复制成新服务（如 `services/pay`）。

## 目录结构

```
services/template/
├── cmd/server/main.go            入口：配置 → NATS → HTTP → 优雅退出
├── internal/config/              .env + config.yml 统一加载、端口公式（含单测）
├── internal/protocol/            30 字节 Meta 线协议、subject 常量（含单测）
├── internal/natsclient/          连接/重连、Handle 订阅、Call 请求、发布事件（含集成测试）
├── internal/service/             业务逻辑层（模板实现：Echo）
├── internal/httpapi/             路由、中间件、健康检查、webhook 模板（含单测）
├── .env.example                  Go 特有参数的可选覆盖示例
├── Dockerfile                    多阶段构建，静态链接 + 非 root 运行
└── Makefile
```

分层原则：`httpapi` 只做协议转换（校验入参、调 `Caller`/`Service`、映射错误码），
`service` 写业务，`natsclient` 只处理传输与 Meta 封包。业务代码不 import `net/http`
或 `nats.go`，方便单测与替换。

## 快速开始

```bash
cd services/template

# 单元测试（不需要 NATS）
go test ./...

# 连接真实 NATS 的集成测试
SVC_TEST_NATS_URL=nats://127.0.0.1:4222 go test ./internal/natsclient -run Integration -v

# 本地运行（指向已有 NATS）
SVC_NATS_URL=nats://192.168.31.186:4222 SVC_HTTP_ADDR=127.0.0.1:18080 go run ./cmd/server

# 构建 / 容器镜像
go build -o bin/template-server ./cmd/server
docker build -t gbserver/template .
```

## 环境变量

| 变量 | 默认值 | 说明 |
|---|---|---|
| `SVC_NAME` | `template` | 服务名，日志字段与 NATS 客户端名 |
| `SVC_HTTP_ADDR` | `:8080` | HTTP 监听地址（**仅纯环境变量回退模式**；有 `config.yml` 时端口按 `(app_type=256, GB_INSTANCE_ID)` 分块计算，此项被忽略；实例 1 为 `:18800`） |
| `SVC_NATS_URL` | `nats://127.0.0.1:4222` | NATS 地址，逗号分隔可配置多个 |
| `SVC_NATS_QUEUE` | `template-svc` | NATS 队列组，同服务多实例共享做负载均衡 |
| `SVC_REQUEST_TIMEOUT` | `2s` | 一次 NATS 命令请求超时 |
| `SVC_SHUTDOWN_TIMEOUT` | `10s` | 优雅退出等待在途请求/排空的时限 |
| `SVC_LOG_LEVEL` | `info` | `debug` / `info` / `warn` / `error` |

配置体系与 C++ 一致：`.env` 存敏感信息（口令 / IP / URL），`config.yml` 用 `${KEY}` 引用；
进程环境变量优先、`.env` 兜底，缺 key 立即 fail-fast 并报出 yml 路径 + key 名。
定位方式：`GB_CONFIG_FILE` 指定 `config.yml`（否则从当前目录向上 6 层找 `res/config/config.yml`），
`GB_ENV_FILE` 指定 `.env`（否则取 yml 同目录的 `.env`），`GB_INSTANCE_ID` 决定实例号（默认 0）。
端口表按 `port_bases[kind] + type_slot(app_type) * port_stride + (instance_id - 1)` 展开，Go 服务用 `app_type=256`（`type_slot=8`）、
`port_bases.go_http: 18000`、`port_stride: 100`，实例 1 为 `18800`，并校验端口全局唯一。找不到 config.yml 时回退到纯环境变量模式。

非法配置会在启动阶段直接失败并打印具体字段；运行期 NATS 断线由客户端后台自动重连
（无限重试、等待 2s、抖动 0.5–2s），与 C++ 侧 cnats 配置保持一致。

## HTTP 接口

| 方法 & 路径 | 说明 | 成功 / 失败状态码 |
|---|---|---|
| `GET /healthz` | 存活探针，不检查下游 | 始终 200 |
| `GET /readyz` | 就绪探针，NATS 必须 `CONNECTED` | 200 / 503 |
| `POST /api/v1/echo` | 演示 HTTP → NATS `template.cmd.echo` → 返回 | 200；空 body 400；超限 413 |
| `POST /api/v1/events/demo` | 发布异步事件 `template.evt.demo` | 202 |
| `POST /api/v1/webhook/{channel}` | 渠道回调模板（**未验签、未落库**，接真实渠道前必须补全） | 200 |

NATS 错误映射：超时 → 504，无响应者/未连接 → 503，其他 → 502。每个响应带
`X-Request-ID`（透传或自动生成），访问日志为单行 JSON。

## 与 C++ 的线协议（重要）

`gb_server` 的 `NatsManager` 会在每条 NATS 消息 body 前拼接 C++ `gb::Meta`
（`#pragma pack(1)`，小端）：

| 偏移 | 长度 | 字段 | 类型 |
|---|---|---|---|
| 0 | 1 | `mode` | `uint8`（0=Msg，1=Request，2=Response） |
| 1 | 8 | `user_unique_id` | `uint64` |
| 9 | 4 | `type` | `uint32` |
| 13 | 1 | `compress_type` | `int8` |
| 14 | 8 | `method` | `uint64` |
| 22 | 8 | `sequence` | `uint64` |

合计 **30 字节**。Go 侧：

- 收到的 payload 用 `protocol.Unwrap` 拆出 `(meta, body)`；`natsclient.Handle` 已自动处理。
- 发送/回复前用 `protocol.Wrap(meta, body)` 拼头；响应使用 `protocol.ReplyMeta(reqMeta)`
  把 `mode` 置为 `Response` 并沿用请求的上下文与序列号。`Call`、`PublishEvent` 已自动处理。
- **body 编码由接口契约决定**：与 C++ protobuf 接口对接时 body 是序列化后的 proto 字节
  （契约放 `res/proto/<domain>.proto`，Go 侧用 `protoc --go_out` 生成）；纯内部或
  HTTP 透传可以用 UTF-8 JSON。模板的 `/api/v1/echo` 原样透传，不关心编码。

C++ 调用本模板的 echo 命令示例：

```cpp
gb::Meta meta{};
meta.mode = gb::MsgMode::Request;
auto r = co_await gb::NatsManager::Instance()->Request<std::vector<uint8_t>>(
    "template.cmd.echo", meta, payload_bytes, std::chrono::seconds(2));
// r.error_code == 0 时 r.value 即 Go 返回的 body
```

Go 侧发往 C++ 的事件（C++ 订阅）：

```cpp
gb::NatsManager::Instance()->Subscribe<std::vector<uint8_t>>(
    "template.evt.demo", [](gb::NatsResult<std::vector<uint8_t>> r) { /* ... */ });
```

## 改造成真实服务（以支付为例）

1. **契约**：在 `res/proto/pay.proto` 定义 `CreateOrderReq/Resp`、`QueryOrderReq/Resp` 等，
   C++ 走现有 protobuf 生成流程，Go 在 `services/pay/api/paypb` 下生成代码；在
   `internal/protocol/subjects.go` 登记 `pay.cmd.create`、`pay.cmd.query`、`pay.evt.paid`。
2. **订阅命令**：在 `main.go` 里 `nc.Handle(SubjectCmdCreate, cfg.NatsQueueGroup, func(...))`
   调用 `service`；业务错误编码进响应 proto 的 `code/msg` 字段，返回 `nil` error，
   不要依赖 `natsclient` 的 500 JSON 兜底。
3. **回调入口**：在 `internal/httpapi` 完善 `handleWebhook`：
   - 验签（渠道公钥/平台证书，失败返回 4xx），限制来源 IP（如渠道提供）；
   - 按渠道流水号建唯一约束做幂等，重复回调直接返回成功；
   - 事务内更新订单状态 + 写 outbox 表，提交后再 `PublishEvent("pay.evt.paid", ...)`，
     确保「订单已支付」和「事件已发出」最终一致；
   - 立即回复渠道成功，重活异步做，避免渠道超时重试。
4. **C++ 发货**：C++ 订阅 `pay.evt.paid`，按 `biz_order_id` 幂等校验并写发货状态；
   丢事件时由定时任务调 `pay.cmd.query` 补单。
5. **安全**：生产环境 NATS 开账号密码/Token 或 TLS；渠道密钥只从环境变量/密钥管理读取，
   不进仓库、不进镜像；日志不要打印完整请求体（可能含敏感信息）。
6. **可观测性**：日志已带 `request_id`，建议把 `biz_order_id` 加进日志字段（与 C++ 对齐），
   再补 `/metrics`（Prometheus）与关键指标：请求耗时、超时数、重连次数、回调重复数。

## 上线前检查清单

- [ ] `go test ./...` 与 NATS 集成测试通过
- [ ] 新服务的 `internal/config` 校验覆盖所有配置项，非法值启动即失败
- [ ] 所有 NATS subject 在 `internal/protocol/subjects.go` 集中定义，和 C++ 侧一致
- [ ] 回调接口已验签、幂等、先落库后发事件
- [ ] 金额/数量等关键字段用整数（分），不用浮点
- [ ] 代码已补丁：超时向下传递 `context`、单条消息 `panic` 不会击穿进程（模板已内置）
