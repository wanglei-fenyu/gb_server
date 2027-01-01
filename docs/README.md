# 文档导航

不知道从哪看？先按你的目的选：

- **第一次接触项目** → 先看 [根 README](../README.md)（5 分钟了解它是什么、怎么起）
- **要实际部署一遍** → [从 0 到部署启动 · 全流程教程](DEPLOY_GUIDE.md)（照抄执行）
- **要改代码 / 搞懂内部机制** → [架构与模块手册（深入篇）](ARCHITECTURE.md)
- **要接监控 / 看指标** → [监控栈上线操作清单](../deploy/MONITORING_CHECKLIST.md)
- **要找某个模块的细节** → 看各目录自己的 `README.md`（下面有索引表）

---

## 按任务找

| 我想做的事 | 看这份 |
|---|---|
| 我该按什么顺序读代码 | [代码阅读路线图（HTML）](code-reading-guide.html)：10 站路线 + 3 条端到端链路 + 7 天计划 |
| 先看整体结构图 | [代码结构与架构图（HTML）](code-structure.html) |
| 从零部署（编译 → 中间件 → 配置 → 启动） | [全流程教程](DEPLOY_GUIDE.md) |
| 用脚本启停 / 开多实例 / 切布局 | [启动与部署脚本手册](SCRIPTS.md) |
| 用面板看状态、翻日志、巡检、改分组 | [启服面板手册](PANEL.md) |
| 起 Prometheus + Grafana、配告警 | [监控栈上线操作清单](../deploy/MONITORING_CHECKLIST.md)、[Prometheus 说明](../deploy/prometheus/README.md) |
| 看 GitHub Actions 代码检查项（含 C++ 托管编译）、可选的 186 自托管 runner | [CI 与代码检查说明](CI_CD.md) |
| 改配置、端口、`.env` | [配置说明](../resource/config/README.md)、[运维手册](operations/README.md) |
| 改 Lua 业务脚本 / 热更新 | [脚本说明](../script/README.md)、[Lua 实现手册](../cpp_services/component/script/README.md) |
| 加一条消息、加一个新服务类型（C++ / Go，大白话步骤） | [怎么加消息、怎么加服务](HOWTO_ADD_MESSAGE_AND_SERVICE.md) |
| 查 NATS subject、消息发给谁、队列组 | [NATS 路由规范](NATS_ROUTING.md) |
| 查线程模型、消息格式、RPC、路由 | [架构与模块手册（深入篇）](ARCHITECTURE.md) |
| 写/查 Go 服务（login/mail/chat） | [Go 服务约定](../go_services/README.md)、[Go 使用手册](../go_services/USAGE.md) |
| 跑测试、加用例 | [测试手册](../tests/README.md) |
| 查 C++20 Modules 迁移计划 / 能力基线 | [迁移计划](modules/MIGRATION_PLAN.md)、[能力基线](modules/CAPABILITY_BASELINE.md) |
| 跑「注册→登录→网关→game」全链路自测 | [Go 使用手册·全链路自测](../go_services/USAGE.md)、根 `start_robot.sh` / `start_robot.bat` |
| 查日志、链路 id、指标含义 | [可观测模块](../cpp_services/base/observability/README.md) |
| 认证、登录、会话、限流 | [安全模块](../cpp_services/base/security/README.md) |
| 加协议字段 / 重生成 protobuf | [protobuf 说明](../cpp_services/protobuf/README.md)、[Go protobuf](../go_services/protobuf/README.md)、[工具说明](../tools/README.md) |
| 生成开发证书 | [resource/ssl 说明](../resource/ssl/README.md)、`tools/gen_dev_certs.sh` |
| 检查模块依赖方向 | `python tools/check_deps.py`，见 [工具说明](../tools/README.md) |
| 生成一套多实例部署目录 | [工具说明 · gen_deploy](../tools/README.md) |

---

## 模块手册索引

每个主要目录下都有一个 `README.md`，讲“这块是干什么的、平时怎么用、有什么坑”。

**C++ 运行时（`cpp_services/`，目录即分层：低层不得依赖高层，`python tools/check_deps.py --strict` 守卫）**

```
cpp_services/
├── base/         L0 基础层   gb.base.*        （define/log/misc/buffer/timer/ctrl/security/observability/msgpack）
├── contracts/    L1 契约     gb.contracts
├── component/    L2 中层组件（物理归拢，模块前缀保持不变）
│   ├── net/          gb.net.*         （io/stream/http/base）
│   ├── script/       gb.script.*
│   └── middleware/   gb.middleware.*  （redis/postgres/nats/etcd/mongodb）
├── runtime/      L3 中上层   gb.runtime.*     （worker/router/rpc/network/http/admin/app）
├── assembly/     L4 高层     gb.assembly.*    （注册胶水 / Lua 绑定 / 中间件装配）
├── server/       L5 业务层   gb.server.<svc>.*
└── protobuf/     生成的 protobuf 代码（gb_proto）
```

| 模块 | 手册 | 一句话 |
|---|---|---|
| `app` | [应用生命周期](../cpp_services/runtime/app/README.md) | 启动、帧循环、生命周期钩子、优雅关闭 |
| `worker` | [Worker 与线程模型](../cpp_services/runtime/worker/README.md) | 线程、任务队列、Lua 状态、分片 |
| `network` | [网络与协议](../cpp_services/component/net/README.md) | 收发消息、拆包、路由分发、背压 |
| `network/http` | [HTTP 与 JSON](../cpp_services/component/net/http/README.md) | HTTP 服务/客户端、统一 JSON 应答 |
| `script` | [Lua 实现手册](../cpp_services/component/script/README.md) | Lua 绑定、沙箱、热重载、切换/回滚 |
| `timer` | [定时器](../cpp_services/base/timer/README.md) | 稳定时钟/系统时钟定时器 |
| `log` | [日志](../cpp_services/base/log/README.md) | `LOG_*` 宏、文件轮转、运行时改级别 |
| `middleware` | [中间件](../cpp_services/component/middleware/README.md) | Redis / PG / NATS / etcd 封装与重连 |
| `observability` | [可观测模块](../cpp_services/base/observability/README.md) | admin 端口、trace_id、指标、Prometheus |
| `security` | [安全模块](../cpp_services/base/security/README.md) | 凭据注入、密码哈希、会话、限流 |
| `buffer` | [缓冲区与压缩](../cpp_services/base/buffer/README.md) | 零拷贝缓冲、gzip/zlib/LZ4 |
| `msgpack` | [msgpack 封装](../cpp_services/base/msgpack/README.md) | RPC/NATS 序列化 |
| `ctrl` / `misc` / `define` | [关闭与信号](../cpp_services/base/ctrl/README.md)、[通用工具](../cpp_services/base/misc/README.md)、[全局定义](../cpp_services/base/define/README.md) | 四阶段关闭、单例/路径/工具、平台宏与代码约定 |

**服务、脚本与部署**

| 目录 | 手册 | 一句话 |
|---|---|---|
| `server` | [服务器进程](../cpp_services/server/README.md) | 4 个 C++ 进程、APP_TYPE、接口 |
| `script` | [Lua 业务脚本](../script/README.md) | 业务脚本入口、改完怎么生效 |
| `resource/config` | [配置说明](../resource/config/README.md) | `.env` + `config.yml`、端口公式、多实例 |
| `resource/ssl` | [开发证书](../resource/ssl/README.md) | 自签证书生成 |
| `deploy` | [部署配置](../deploy/README.md) | 监控目录总览、[上线清单](../deploy/MONITORING_CHECKLIST.md) |
| `go_services` | [Go 服务约定](../go_services/README.md) | 目录结构、与 C++ 的 NATS/HTTP 通信 |
| `tests` | [测试手册](../tests/README.md) | 测试套件、按模块找用例、怎么跑 |
| `tools` | [工具说明](../tools/README.md) | 启停/巡检/生成/证书等脚本 |
| `cmake` / `profiles` | [构建脚本](../cmake/README.md)、[Conan profiles](../profiles/README.md) | 构建目标套路、编译器 profile |
| `protobuf`（C++） | [protobuf 说明](../cpp_services/protobuf/README.md) | 生成代码方式、DLL 宏 |
| `docs/operations` | [运维手册](operations/README.md) | 启动前置、端口表、配置、发布回滚、排障 |

---

## 看代码前先知道

- **配置**：`.env` 放敏感信息（不入库），`config.yml` 放结构并写 `${KEY}`；进程环境变量优先于 `.env`。C++ 和 Go 共用。
- **C++ 模块目录与分片**：一个模块独占一个目录，文件扁平放置并用文件名编码身份——主接口 `<模块名>.cppm`、实现单元 `<模块名>.cpp`、分片 `<模块名>-<分片>.cppm` / `<模块名>-<分片>[-<描述>].cpp`（分片内部 `export module <主模块> : <分片>;`，模块内 `import :<分片>;`）。只在本模块内用的主题做分片；要跨模块复用的拆成独立模块目录（如 `base/config`、`base/handoff`、`base/trace`、`server/db/core`）。外部统一 `import <主模块>;`，不直接引用分片；纯实现单元 `.cpp` 只写 `module <主模块>;`。公共层模块单目录扁平；`server/<svc>/` 下的业务模块按分片分子目录：`server/<svc>/core/`、`server/<svc>/app/` 模块根只放主接口 `<svc>_<kind>.cppm`，每个分片的 `.cppm` / `.cpp` 放进 `core/<分片>/`、`app/<分片>/`，子目录内文件直接用分片名 `<分片>.cppm` / `<分片>[-<描述>].cpp`（不再重复模块前缀；子目录只是文件归类，不改变模块声明和构建边界）。每个分片的全局模块片段（`module;` 与 `export module` 之间）只包含该分片自己用到的头文件：MSVC 会把全局模块片段随 BMI 存进每个分片，全量照抄主接口的头文件列表会让每个分片都膨胀到几十 MB、编译时间飙升；聚合用的主接口只 `export import :<分片>;`，最多补 `<chrono>` / `<system_error>` / `<asio/error.hpp>` 供 `std::error_code` 的 ADL 查找。
- **端口**：`port_bases[kind] + app_type * port_stride + (instance_id - 1)`，实例 1 时 db=11100/30100、game=11200/30200、scene=11300/30300、gateway=11400/30400，实例 2 各 +1。
- **日志**：统一在 `logs/<服务名>/<服务名><实例号>_<时间戳>.log`，Lua 和 Go 也一样。
- **测试**：`gb_tests` 不带筛选时按套件分进程跑，基线结果和用法看 [测试手册](../tests/README.md)。

## 已知边界（别踩坑）

- 热重载不会保留 Lua 全局变量/闭包状态，需要保留的状态用 `OnHotLeave` / `OnHotEnter` 落到 C++ 或存储里。
- trace_id 覆盖 HTTP、NATS、Redis/PG 回调、RPC 回调上下文还原和日志；自定义 KCP/TCP 帧内不传播 trace。
- Lua 沙箱在 Release 下禁用 `io/debug/ffi/jit`，只有 Debug 模式开放调试器。
