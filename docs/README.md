# gb_server 帮助手册 · 总索引

这是一份**按模块组织的使用手册**：项目里每个主要目录下都有自己的 `README.md`，讲清楚
"这个模块是干什么的、里面有什么、平时怎么用、有哪些坑"。本文件是索引，负责把它们串起来。

- 想**从零到部署启动（照抄执行）**：看 [**从 0 到部署启动 · 全流程教程**](DEPLOY_GUIDE.md)（环境 → 编译 → 测试 → 中间件 → 配置 → 运维检测 → 多实例 → 脚本启动）。
- 想**用启动 / 部署脚本**（一键启停、多实例、生成部署目录）：看 [**启动与部署脚本手册**](SCRIPTS.md)。
- 想**在一个窗口里启停、看日志、巡检、单独增删实例、编辑分组、改多实例布局**：看 [**启服面板手册**](PANEL.md)，入口是根目录 `server_panel.bat`。
- 想**编译运行**：看 [根目录 README](../README.md) 与 [运维手册](operations/README.md)。
- 想**改配置**：看 [配置说明](../res/config/README.md)。
- 想**改 Lua 脚本 / 做热更新**：看 [脚本目录](../script/README.md) 与 [Lua 实现手册](../src/script/README.md)。
- 想**查接口 / 指标 / 排障**：看 [运维手册](operations/README.md) 与 [可观测模块](../src/observability/README.md)。

> 根 [README.md](../README.md) 保留编译、架构与业务概览；模块级说明一律放在各模块自身目录下，
> 便于"看代码时顺手就能看到说明"。

---

## 一、按任务找文档（最常用）

| 我想做的事 | 先看这份 |
|---|---|
| **从 0 到部署启动（完整教程）** | [**全流程教程**](DEPLOY_GUIDE.md) |
| 第一次构建 / 跑起来 | [运维手册·启动前置](operations/README.md)、[构建配置](../cmake/README.md)、[profiles](../profiles/README.md) |
| 一键启动 / 停止整套服务 | [**启动与部署脚本手册**](SCRIPTS.md)、[全流程教程·脚本启动](DEPLOY_GUIDE.md)、根 `start_all.*` / `stop_all.*` |
| 改两行参数就开多个实例 | [脚本手册·quick_start](SCRIPTS.md#4-多实例快速启动quick_start)、`quick_start.bat` |
| 不想对着一排黑窗口启停 / 看日志 / 切布局 | [启服面板手册](PANEL.md)、根 `server_panel.bat` |
| 接监控 / 配告警 / 一键巡检 | [全流程教程·运维检测](DEPLOY_GUIDE.md)、[Prometheus 说明](../deploy/prometheus/README.md)、[工具手册·check_health.py](../tools/README.md) |
| 接 Grafana 看板 / 看指标图 | [Grafana 看板接入](../deploy/prometheus/README.md#7-grafana-看板接入)、[Grafana 资源](../deploy/grafana/README.md)（Go 侧看板 `gb_go_services.json`） |
| 设置环境变量、端口、密钥 | [配置说明](../res/config/README.md)、[安全模块](../src/security/README.md) |
| 生成多实例部署目录（env + yml） | [工具手册·gen_deploy.py](../tools/README.md) |
| 改 Lua 脚本并让它生效 | [脚本目录](../script/README.md)（改哪个文件、怎么触发） |
| 线上热修 bug | [运维手册·Lua 热更新](operations/README.md)、[Lua 实现手册](../src/script/README.md) |
| 看日志、查链路 ID | [日志模块](../src/log/README.md)、[可观测模块](../src/observability/README.md) |
| 接 Prometheus / 配告警 | [部署目录](../deploy/README.md)、[Prometheus 说明](../deploy/prometheus/README.md) |
| 调认证接口 | [安全模块](../src/security/README.md)、[服务器进程](../server/README.md) |
| 查 NATS 消息该发给谁 / 队列组 / 广播规则 | [**NATS 路由规范**](NATS_ROUTING.md) |
| 排查连接断了 / 消息丢了 | [中间件模块](../src/middleware/README.md)、[网络模块](../src/network/README.md) |
| 加测试 / 跑回归 | [测试手册](../tests/README.md)（含"按模块找用例"速查表） |
| 跑「注册→登录→gate→game」全链路自测 | [Go 使用手册·全链路自测机器人](../go_services/USAGE.md#10-全链路自测机器人)、根 `start_robot.bat` / `start_robot.sh` |
| 检查模块耦合 / 依赖方向 | [工具手册·check_deps.py](../tools/README.md) |
| 第一次跑 Go 服务 / 配 Go 服务 | [Go 服务使用手册](../go_services/USAGE.md)、[配置说明](../res/config/README.md) |
| 写新的 Go 服务 | [go_services 约定](../go_services/README.md)、[Go protobuf 生成物](../go_services/protobuf/README.md) |
| 生成开发证书 / 重生成 protobuf | [工具目录](../tools/README.md)、[res/ssl](../res/ssl/README.md)、[protobuf](../protobuf/README.md)、[Go protobuf 生成物](../go_services/protobuf/README.md) |

---

## 二、模块手册全表

### 2.1 运行时与框架（`src/`）

| 模块 | 手册 | 一句话说明 |
|---|---|---|
| `app` | [应用生命周期](../src/app/README.md) | `App`/`ServerApp`、帧循环、生命周期钩子、优雅关闭 |
| `worker` | [Worker 与线程模型](../src/worker/README.md) | 任务队列、Lua 状态、背压水位、脚本代 |
| `timer` | [定时器](../src/timer/README.md) | 稳定/系统定时器、归属标签与按代清理 |
| `log` | [日志](../src/log/README.md) | `LOG_*` 宏、文件轮转、运行时改级别、`tid=` 前缀 |
| `ctrl` | [关闭与信号](../src/ctrl/README.md) | 四阶段关闭状态机 |
| `define` | [全局定义](../src/define/README.md) | 平台宏、`MY_DEBUG_MODE`、命名空间与代码约定 |
| `misc` | [通用工具](../src/misc/README.md) | 单例、`env:`/`file:` 密钥注入、路径、MD5、字符串工具 |
| `buffer` | [缓冲区与压缩](../src/buffer/README.md) | 分块缓冲、LZ4/Gzip/Zlib |
| `msgpack` | [msgpack 封装](../src/msgpack/README.md) | RPC/NATS 序列化 |
| `network` | [网络与协议](../src/network/README.md) | 帧校验、优雅关闭、分发、背压、路由与 RPC 指标 |
| `network/http` | [HTTP 与 JSON](../src/network/http/README.md) | glaze 统一应答、`X-Trace-Id`、Lua HTTP 桥 |
| `middleware` | [中间件](../src/middleware/README.md) | Redis/PG/NATS/ETCD 重连、配置校验、trace 回调传播 |
| `observability` | [可观测模块](../src/observability/README.md) | admin 端点、trace_id 全链路、指标全表、Prometheus |
| `security` | [安全模块](../src/security/README.md) | 凭据出库、Argon2id、会话 token、限流、认证接口 |
| `script` | [Lua 沙箱与热重载（实现手册）](../src/script/README.md) | 沙箱矩阵、切换流程、钩子、回滚、定时器归属 |

### 2.2 配置、脚本、进程与部署

| 目录 | 手册 | 一句话说明 |
|---|---|---|
| `res/config` | [运行配置](../res/config/README.md) | `.env` + `config.yml`、`${KEY}`、端口公式、多实例部署 |
| `res/ssl` | [开发证书](../res/ssl/README.md) | 自签证书生成，禁止入库 |
| `script` | [Lua 业务脚本](../script/README.md) | 改哪个文件、改完怎么生效、沙箱能写什么 |
| `server` | [服务器进程](../server/README.md) | 4 个进程、APP_TYPE、认证接口、管理面 |
| `deploy` | [部署配置](../deploy/README.md) | 目录总览与接入前提 |
| `deploy/prometheus` | [Prometheus 接入](../deploy/prometheus/README.md) | 抓取、告警规则、token 文件、Grafana 看板接入（第 7 节）、排查 |
| `deploy/grafana` | [Grafana 看板资源](../deploy/grafana/README.md) | 预置数据源与看板《gb_server 运行总览》、compose 一键起监控栈 |
| `tools` | [工具与第三方源码](../tools/README.md) | 证书脚本、protoc、luasocket |
| `cmake` | [构建脚本](../cmake/README.md) | `base.cmake`/`def.cmake`、标准目标套路、构建坑 |
| `profiles` | [Conan profiles](../profiles/README.md) | 6+1 个 profile 与构建模式的关系 |
| `protobuf` | [Protobuf 生成代码](../protobuf/README.md) | 生成方式、DLL 宏、与 30 字节 Meta 的区别 |
| `tests` | [测试手册](../tests/README.md) | 五套件、按模块找用例、基线结果 |
| `go_services` | [Go 服务约定](../go_services/README.md) | 目录约定、与 C++ 的 NATS/HTTP 通信 |
| `go_services` | [Go 服务约定](../go_services/README.md)、[使用手册](../go_services/USAGE.md)、[Go protobuf 生成物](../go_services/protobuf/README.md) | 公共层（日志/指标/etcd）、30 字节 Meta 对齐、从零上手与排障 |
| `docs/operations` | [运维手册](operations/README.md) | 启动前置、端口总表、配置参考、发布/回滚、排障 FAQ |
| `docs` | [从 0 到部署启动 · 全流程教程](DEPLOY_GUIDE.md) | 分模块的上手教程：环境/构建/测试/中间件/配置/运维检测/多实例/脚本启动 |

---

## 三、2026-12-26 改动总览

| 批次 | 相关手册 |
|---|---|
| NATS 路由规范：队列组、subject 构造契约、广播规则、登录失效重试 | [NATS 路由规范](NATS_ROUTING.md) |
| 多逻辑 Worker：`config.yml` 的 `worker:<服务>`、按玩家分片、NATS 进程级分片订阅、db/game/gateway 分片状态；scene 切 Stateful 实体路由（场景固定归属 Worker、玩家按 `player_id` 绑定到场景 Owner、跨片进场景转发、动作本地广播） | [NATS 路由规范·多逻辑 Worker 分片](NATS_ROUTING.md#5-多逻辑-worker-分片进程内)、[Worker 模块](../src/worker/README.md)、[配置说明](../res/config/README.md)、[根 README](../README.md) |
| 日志目录统一为 `logs/<服务>/<服务><实例号>_<时间戳>.log`，Lua 日志补上文件名与行号 | [日志模块](../src/log/README.md) |
| 启服面板与分组编辑、布局增删实例 | [启服面板手册](PANEL.md) |
| 全链路自测、巡检与部署脚本同步 | [工具手册](../tools/README.md)、[脚本手册](SCRIPTS.md)、[测试手册](../tests/README.md) |

## 四、2026-12-25 改动总览（按批次）

今天的工作按下面顺序推进，每个批次的具体说明都在对应模块手册里。

| 批次 | 相关手册 |
|---|---|
| 代码审查与全面修复：协议边界、关闭流程、Redis/PG 生命周期、背压、路由快照、定时器异常 | [网络](../src/network/README.md)、[中间件](../src/middleware/README.md)、[关闭与信号](../src/ctrl/README.md) |
| 建立五套件测试体系 `tests/` | [测试手册](../tests/README.md) |
| 中间件自动重连 + 配置校验 + `Init()` 检查 | [中间件](../src/middleware/README.md)、[运维手册](operations/README.md) |
| Go 服务 `go_services`（NATS + HTTP + 监控） | [Go 服务约定](../go_services/README.md) |
| HTTP JSON 响应迁移到 glaze | [HTTP 与 JSON](../src/network/http/README.md) |
| 公共运维底座：admin 端口、日志配置化/轮转、密钥注入、`App::Init` 失败路径 | [运维手册](operations/README.md)、[可观测](../src/observability/README.md)、[安全](../src/security/README.md) |
| 安全 P0：凭据/证书出库、Argon2id、会话 token、限流、统一文案 | [安全模块](../src/security/README.md) |
| 可观测一期：trace_id 全链路 + Prometheus 抓取/告警 | [可观测](../src/observability/README.md)、[Prometheus](../deploy/prometheus/README.md) |
| 可观测收尾：连接/消息/RPC/重连/队列/背压指标 | [可观测](../src/observability/README.md)、[网络](../src/network/README.md)、[中间件](../src/middleware/README.md) |
| Lua 沙箱收紧 + 源文件直改热重载（watcher / GM 命令） | [Lua 实现手册](../src/script/README.md)、[脚本目录](../script/README.md) |
| 耦合治理：切断 2 条反向依赖、加 `tools/check_deps.py` 守卫、Linux 双端构建回归 | [工具手册](../tools/README.md)、[网络模块](../src/network/README.md)、[可观测模块](../src/observability/README.md) |
| 测试目录收敛第一步：从旧 `test/unit_test` 迁入 97 个细粒度用例（msgpack / route / scheduler），`gb_tests` 全量改为按套件分进程 | [测试手册](../tests/README.md) |
| 测试目录收敛第二步：KCP 多连接测试迁入 `tests/unit/`，删除旧 `test/` 目录与根 CMake 6 个目标，清理脚本/手册引用 | [测试手册](../tests/README.md)、[构建脚本](../cmake/README.md) |

---

## 五、全项目约定（看代码前先知道）

- **配置来源**：`res/config/.env` 存敏感信息（口令/IP/token/URL，不入库），`res/config/config.yml`
  存结构并用 `${KEY}` 引用；**进程环境变量优先于 `.env`**（容器/CI 注入同名变量即可覆盖文件中的值），
  `.env` 兜底，缺 key 立即 fail-fast。C++ 与 Go 共用一份。
  `file:<PATH>` 仍可作 Docker secrets 通道。
- **端口**：`port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`（每类从 1 开始、按类型自动分块），加载器校验全局唯一；
  admin 监听 `GB_BIND_IP`（默认 `0.0.0.0`）—— 实例 1 时 db `30100`、game `30200`、scene `30300`、gateway `30400`；
  业务端口与多实例生成见 [配置说明](../res/config/README.md)、[工具手册](../tools/README.md)。
- **逻辑 Worker**：`config.yml` 的 `worker.<服务名>` 控制每个 C++ 进程的 Normal Worker 数量（1..64，缺省 1）；分片按 `key % N`，Router 与 NATS 分片订阅规则一致，详见 [NATS 路由规范](NATS_ROUTING.md#5-多逻辑-worker-分片进程内)。
- **错误处理**：返回 `0` 成功、`-1` 失败；启动校验失败由 `main` 检测 `App::Init() != 0` 并以退出码 `1` 结束。
- **代码风格**：C++23、`#pragma once`、`gb` 命名空间、4 空格缩进、指针对齐靠左
  （详见 [全局定义](../src/define/README.md)）。
- **测试基线**：`[unit]` 299 cases / 1967 assertions（含从旧 `test/unit_test` 迁入的 97 个细粒度用例与 KCP 测试、多逻辑 Worker 与 scene 分片用例、gateway/game 掉线通知链路与 scene 离线清理用例、主线程 Lua 入口与外部切换用例）、
  `[lua-unit]` 7 files / 40 cases、`[lua-integration]` 4 files / 32 cases、
  `[microbench]` 6 cases、`[macrobench]` 3 cases / 3075 assertions，全通过。
  `gb_tests` 不带筛选参数时按套件分进程运行（各套件对 main worker / thread_local 状态的假设互斥），
  详见 [测试手册](../tests/README.md)。

## 六、仍需人工处理 / 已知边界

- 旧口令 `fengyu` 与旧证书曾进入 Git 历史，**需要人工轮换**；仓库内脚本已无写死口令
  （历史脚本归档到 `tests/lua/legacy/` 并改为读取环境变量，旧 `test/` 目录已删除），见 [安全模块](../src/security/README.md)。
- `gateway_server` 已模块化（`SessionTable` / `ForwardRouter` / `GameLinkManager` /
  `GatewayHandlers`），会话绑定改为首包经 `gb.player.route.get` 查共享花名册并做同组校验；
  尚未接入 `/api/session/verify` 的 token 二次校验（本期机器人链路只用 player_id + 花名册）。
- trace_id 尚未覆盖自定义 KCP/TCP 帧、RPC 调用、Worker 间普通消息投递。
- Lua 全局/闭包状态不跨热重载保留，需用 `OnHotLeave` / `OnHotEnter` 持久化。
- 模块边界目前靠 `tools/check_deps.py` 静态守卫，**尚未拆成静态库**；`collectAllSrcFiles`
  全量 glob 的问题仍在，见 [工具手册](../tools/README.md)。
