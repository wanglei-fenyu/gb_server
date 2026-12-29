# gb_server

一个用 **C++23** 写的网络游戏服务器，外加三个用 **Go** 写的辅助服务（登录 / 邮件 / 聊天）。
主要跑在 Linux 上，Windows 用来开发调试。

- 第一次跑起来：看 [从 0 到部署启动 · 全流程教程](docs/DEPLOY_GUIDE.md)
- 想改代码、查机制：看 [架构与模块手册（深入篇）](docs/ARCHITECTURE.md)
- 找某份文档：看 [文档导航](docs/README.md)
- 改完确认没坏：看 [测试手册](tests/README.md)

---

## 这个项目长什么样

一句话：**玩家登录由 Go 的 login 服务管，进游戏后的长连接走 gateway，逻辑分在 game 和 scene 里，db 管账号和存储，彼此之间用 NATS 传消息。**

```
客户端
  │  HTTP 登录（账号/密码）
  ▼
login-server (Go) ──NATS──▶ db_server 校验账号、发会话 token，并告诉客户端该连哪个 gateway
  │
  ▼  TCP 长连接
gateway_server ──▶ game_server / scene_server   （同机或跨进程，经 NATS 转发）
  │
  ├── 在线时：gateway 把客户端消息转给 game/scene，把回包发回客户端
  └── 断线时：gateway 通知 game 和 scene 把这个玩家清掉
```

`mail-server`（邮件）和 `chat-server`（聊天）是独立的 Go 业务服务。业务脚本用 Lua 写，放在 `script/`。

### 都有哪些进程（默认实例 1）

| 进程 | 语言 | 干什么的 | 对外端口 |
|---|---|---|---|
| `login-server` | Go | 客户端登录 HTTP 入口，串起 db 校验和 game 登录 | HTTP 18500 |
| `gateway_server` | C++ | 客户端长连接网关，转发消息、检测断线 | TCP 11400 |
| `game_server` | C++ | 游戏逻辑（玩家数据、活动等） | TCP 11200 |
| `scene_server` | C++ | 场景逻辑（玩家在哪个场景、场景内行为） | TCP 11300 |
| `db_server` | C++ | 账号认证、数据库读写 | TCP 11100，HTTP 20100 |
| `mail-server` / `chat-server` | Go | 邮件 / 聊天 | HTTP 18600 / 18700 |

每个 C++ 进程还有一个**运维管理端口**（看指标、探活、热更 Lua）：
db `30100`、game `30200`、scene `30300`、gateway `30400`。
端口统一按 `基准端口 + 服务类型×100 + (实例号-1)` 算，**实例 2 全部 +1**（game2 是 30201，以此类推）。
规则细节看 [配置说明](resource/config/README.md)。

---

## 跑起来（最短路径）

### 0. 准备

- 一个 PG、一个 Redis、一个 NATS、一个 etcd（本机或内网都行）
- 生成 `.env`（**不入库**，里面是口令和 token）：

```bash
./tools/init_env.sh        # Windows 用 tools\init_env.bat
# 它会把 resource/config/.env 补全并生成随机 GB_ADMIN_TOKEN；
# 你只需要按实际改 PG / Redis / NATS / etcd 地址、GB_PG_PASSWORD、GB_REDIS_PASSWORD、GB_ADVERTISE_IP（本机内网 IP）
```

### 1. 编译

**Linux**（建议在 Python 虚拟环境里装 conan）：

```bash
conan install . -pr=profiles/clang_debug_pr --build=missing
cmake --preset conan-debug --fresh
cmake --build --preset conan-debug --parallel

# Go 服务
cd go_services && make build && cd ..
```

**Windows**（在 “x64 Native Tools Command Prompt for VS” 里执行）：

```bat
install_deps.bat
conan install . -pr=profiles/msvc_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

产物在 `build/Debug/Debug/bin/`。

### 2. 启动

```bash
# 单进程：-s 可选 db / game / scene / gateway / login / mail / chat，-i 是实例号（默认 1）
./start_process.sh -s db -t Debug
./start_process.sh -s login -t Debug
./start_process.sh -s gateway -t Debug
./start_process.sh -s game -t Debug
./start_process.sh -s scene -t Debug

# 或者一键启停整套（默认 Debug、每类实例 1）
./start_all.sh            # Windows: start_all.bat
./stop_all.sh
```

**想开多个 game / gateway / scene**：改 `tools/quick_start.py` 顶部的 `LAYOUT`（`instances` 写实例号，`groups` 写哪些实例一组；`groups` 只用来生成 `-g` / `-w`，不写进 `config.yml`），然后：

```bash
./quick_start.sh plan        # 先看展开后的进程和端口，确认没错
./quick_start.sh start -b    # 后台启动
./quick_start.sh status
./quick_start.sh stop
```

不想开一堆黑窗口？用启服面板：Windows `server_panel.bat`，Linux `./server_panel.sh`，
能看状态、启停、翻日志、巡检、改布局，说明见 [启服面板手册](docs/PANEL.md)。

### 3. 看监控（可选但推荐）

仓库带了 Prometheus 抓取配置和 Grafana 看板，Docker 一键起：

```bash
docker compose -f deploy/grafana/docker-compose.yml up -d   # 浏览器打开 http://127.0.0.1:3300（默认端口，可用 GB_GRAFANA_PORT 改）
```

完整步骤、验收命令、常见报错都在 [监控栈上线操作清单](deploy/MONITORING_CHECKLIST.md)。

---

## 上手前记住这几件事

- **配置分两份**：`resource/config/.env` 放敏感信息（口令、IP、token），`resource/config/config.yml` 放结构并用 `${KEY}` 引用它。进程环境变量优先于 `.env`。
- **启动前必须有 `GB_ADMIN_TOKEN`**（至少 16 字符）；`db_server` 还必须要有 PG / Redis 口令。缺了会直接退出并说明原因。
- **一个 C++ 进程里跑着多个 Worker 线程**：每个 Worker 有自己的帧循环和 Lua 状态。玩家消息按 `player_id` 固定落在同一个 Worker 上（不用到处加锁）。`config.yml` 的 `worker.<服务>` 决定数量，默认 1（当前仓库 game=4、gateway=4、scene=2、db=2）。
- **主线程不跑玩家业务**：只有 `uid == 0` 的系统消息、HTTP 默认请求会进主线程。主线程的 Lua 入口是 `script/common/main_worker.lua`，可以用 `config.yml` 的 `lua.main_entry` 换成别的脚本。
- **Lua 业务脚本**：各服务入口在 `script/server/<服务>/main.lua`，改完可以热重载，先看 [脚本说明](script/README.md)。
- **C++ 和 Go 怎么通信**：NATS + HTTP。消息发到哪个 subject、队列组怎么算，看 [NATS 路由规范](docs/NATS_ROUTING.md)。

---

## 目录速览

| 目录 | 里面是什么 |
|---|---|
| `cpp_services/` | C++ 框架：`base/` + `contracts/` + `component/`（`net` / `script` / `middleware`）+ `runtime/` + `assembly/`；生命周期、Worker/调度、网络与消息、路由、RPC、Lua、HTTP、定时器、日志、Redis/PG/NATS/etcd 封装、安全、可观测 |
| `cpp_services/server/` | 各 C++ 服务入口与业务逻辑：`db` / `game` / `scene` / `gateway`（每个服务一个目录：`main.cpp` + `CMakeLists.txt` + `core/` + `app/`，分片各自子目录） |
| `go_services/` | Go 服务：`login` / `mail` / `chat`，公共层在 `internal/common` |
| `script/` | Lua 业务脚本 |
| `resource/` | 配置（`config.yml`、`.env.example`）、协议 `.proto`、证书等资源 |
| `cpp_services/protobuf/` | 由 `resource/proto/*.proto` 生成的 C++ 代码（别手改） |
| `deploy/` | 监控：Prometheus 抓取/告警、Grafana 数据源与看板、上线清单 |
| `tests/` | C++ 单测与基准、Lua 单测与集成测试 |
| `tools/` | 工具脚本：`init_env`、`quick_start`、`gen_deploy`、`check_health`、启服面板、证书/协议生成 |
| `docs/` | 文档：部署教程、脚本手册、面板手册、NATS 路由、架构深入篇 |
| `cmake/`、`profiles/` | 构建配置与 Conan 编译 profile |

每个主要目录里都有自己的 `README.md`，讲那一块具体怎么用。

---

## 按任务找文档

| 我想做的事 | 看这里 |
|---|---|
| 从零部署一遍 | [全流程教程](docs/DEPLOY_GUIDE.md) |
| 用脚本启停 / 多实例 | [启动与部署脚本手册](docs/SCRIPTS.md)、[启服面板手册](docs/PANEL.md) |
| 起 Prometheus + Grafana | [监控栈上线操作清单](deploy/MONITORING_CHECKLIST.md) |
| 改配置、端口、`.env` | [配置说明](resource/config/README.md)、[运维手册](docs/operations/README.md) |
| 改 Lua 脚本 / 热更新 | [脚本说明](script/README.md)、[Lua 实现手册](cpp_services/component/script/README.md) |
| 查 NATS subject / 消息发给谁 | [NATS 路由规范](docs/NATS_ROUTING.md) |
| 看线程/消息/RPC/路由机制 | [架构与模块手册（深入篇）](docs/ARCHITECTURE.md) |
| 写 Go 服务 / 查 Go 接口 | [Go 服务约定](go_services/README.md)、[Go 使用手册](go_services/USAGE.md) |
| 跑测试 / 加用例 | [测试手册](tests/README.md) |
| 查日志、链路 id、指标 | [可观测模块](cpp_services/base/observability/README.md) |
| 调账号、登录、会话、限流 | [安全模块](cpp_services/base/security/README.md) |
| 找全部分文档 | [文档导航](docs/README.md) |

---

## 代码约定（改代码前扫一眼）

- C++23，`#pragma once`，`gb` 命名空间，4 空格缩进，指针靠左（`int* p`）。
- 返回 `0` 成功、`-1` 失败；启动校验失败直接退出码 1，不带着半截状态跑。
- 新增 C++ 源文件不用改 CMake：目标会自动收集 `cpp_services/` 下所有文件。
- 明文口令、证书、`.env`、`deploy/prometheus/secrets/` 都不入库，已写进 `.gitignore`。
- 改完跑一下 `python tools/check_deps.py`（模块依赖检查）和 `tests/` 里的测试。
