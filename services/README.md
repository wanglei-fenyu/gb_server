# services/ — Go 侧独立服务

> 📖 项目手册总索引：[docs/README.md](../docs/README.md)。

C++ 服务器（`server/`、`src/`）之外的独立 Go 服务放在这里，按服务名分目录，每个服务
是一个独立的 Go module，独立构建、独立部署，互不依赖。

```
services/
├── README.md        ← 本文件：目录约定与通信协议摘要
└── template/        ← 标准模板（NATS + HTTP），复制它来新建服务
```

> 想先把模板跑起来、配环境变量或查排障，看 [Go 模板使用手册](template/USAGE.md)。

## 什么时候放这里

| 适合放 Go 服务 | 不适合放这里 |
|---|---|
| 对接第三方渠道（支付、短信、推送、实名）——SDK 与密钥都在渠道方生态里 | 游戏核心逻辑、帧循环、实体/场景管理（留在 C++） |
| 需要 HTTP 回调入口（webhook）、对账定时任务、运营后台 API | 已有 C++ 中间件封装（Redis/PG/NATS 等）能直接覆盖的内部逻辑 |
| 团队更熟 Go / 生态库只有 Go 版的服务 | 需要和 C++ worker 共享内存或低延迟（<1ms）的热路径 |

C++ 客户端负责游戏逻辑与发货，Go 服务负责外部业务与渠道集成；两边只通过 NATS
消息和（少量）HTTP 调用交互，不共享数据库表。

## 新建一个服务

```bash
cp -r services/template services/pay
cd services/pay
# 1. 改 module 路径：把 go.mod 里的 gbserver/services/template 改成 gbserver/services/pay
# 2. 全局替换 import 路径：grep -rl 'gbserver/services/template' . | xargs sed -i 's#gbserver/services/template#gbserver/services/pay#g'
# 3. 按 README 改 internal/protocol/subjects.go（登记 subject）、internal/service（写业务）、
#    internal/httpapi（路由）、internal/config（环境变量默认值）
# 4. 改 SVC_NAME 默认值，接入启动脚本 / 容器编排
```

命名约定：目录名用小写单词（`pay`、`push`、`sms`），NATS subject 用
`<domain>.cmd.<action>`（同步命令）与 `<domain>.evt.<event>`（异步事件），
跨服务的 proto 契约统一放 `res/proto/<domain>.proto`。

## 与 C++ 的通信方式

| 场景 | 通道 | C++ 侧用法 | Go 侧用法 |
|---|---|---|---|
| 同步命令（下单、查单） | NATS Request/Reply | `NatsManager::Request<T>` | `natsclient.Client.Handle`（回复）+ `Call` |
| 异步通知（支付成功、退款） | NATS Publish/Subscribe | `NatsManager::Publish` / `Subscribe` | `PublishEvent` / `Handle` |
| 第三方回调 / 后台接口 | HTTP | 不经过 C++（渠道直连 Go） | `httpapi` 的 `/api/v1/webhook/{channel}` |
| 内部诊断 | HTTP | 运维/探活 | `/healthz`、`/readyz` |

**关键约束**：C++ 的 `NatsManager` 在每条 NATS 消息前都会拼一个 30 字节的 `gb::Meta`
（`#pragma pack(1)`）。Go 侧必须用 `internal/protocol` 的 `Wrap/Unwrap` 处理，否则
C++ 收到的 body 会错位。布局见 `services/template/README.md`。

## 通用要求（新服务必须满足）

- 配置只来自环境变量，启动时集中校验，非法配置直接退出非 0。
- NATS/HTTP 客户端必须带自动重连；`/readyz` 反映依赖真实状态。
- 收到退出信号（SIGINT/SIGTERM）先停 HTTP 再排空 NATS，日志输出结构化 JSON。
- 对外接口幂等：付款/发货类操作以业务单号建唯一约束，重复消息/回调直接返回成功。
- 渠道密钥、数据库口令只放环境变量或密钥管理，不入库、不进镜像。
