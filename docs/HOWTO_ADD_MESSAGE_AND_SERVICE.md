# 怎么加一条消息、怎么加一个新服务（大白话版）

这份文档不背概念，只讲「照着改哪几个文件」。
如果你要动手，建议先打开对应的现成文件照葫芦画瓢，比看任何说明都快。

---

## 一、先把三句话弄明白

### 1. 消息是什么

一条消息就是 **一个数字编号 + 一串数据**。

- 数字编号告诉程序「这是干什么的事」，比如 `20` 是注册、`21` 是登录、`60001` 是发邮件；
- 数据是具体的内容，比如用户名、密码，用 protobuf 定义（在 `resource/proto/<功能域>/*.proto`，
  目录归属见 `resource/proto/README.md`；消息方式见 `docs/PROTO_GUIDE.md`）。

发消息的人带上编号，收消息的人按编号查表找到对应的处理函数。**两边数字对不上，就谁也收不到谁。**

### 2. 编号不是随便挑的

编号按一个公式算：

```
消息编号 = 段位 × 10000 + 段内序号
```

「段位」决定这条消息归哪个服务管、怎么送过去，目前是这样分的：

| 段位 | 归谁 | 怎么送 | 例子 |
|---|---|---|---|
| 0 | 进程内 / 服务间管理（网关不转发） | 内部或 NATS | 心跳 10/11、注册 20、登录 21、选址 23 |
| 4 | game | TCP 专线，同组 | 40001、40002 |
| 5 | scene | 客户端 KCP 直连（网关不转发；网关与 scene 之间只有 NATS 离线广播） | 50001、50002 |
| 6 | mail | NATS 队列组 | 60001 |
| 7 | chat | NATS 队列组 | 70001 |
| 8 及以后 | 预留给新服务 | 按新服务定 | 暂未使用 |

### 3. 有一份「总账本」

`resource/config/message_ids.yml` 是**唯一的编号总账本**，C++ 和 Go 启动时都会读它自己校验。

- 账本里一行就同时写明了「编号是多少」和「该发给谁、走什么通道」；
- 填错了服务**直接启动失败**，不会静默出错，这是好事；
- 规矩只有一条：**编号只增不改、不复用**。废弃的消息别删掉，标 `deprecated: true` 留着当墓碑，不然老客户端发来的旧编号会被新代码错解。

> 顺带一提：`cpp_services/contracts/message_type.h` 里还能看到 `10000 / 20000 / 30000` 这些老编号（AI、寻路、HTTP），那是早期预留，现在新加消息**别往那几个数字上填**，按总账本的段位公式来。

---

## 二、怎么加一条消息

### 场景 A：给 db 加一条新请求（最常见）

举个例子：想加一个「查玩家背包」的请求，由 Go 的 login 发问、C++ 的 db 回答。

**第 1 步：在总账本登记编号**

打开 `resource/config/message_ids.yml`，在段 0 那一片加一行：

```yaml
- { segment: 0, index: 31, name: player_bag_get, proto: PlayerBagGetReq, transport: nats, app: db, subject: db.req }
```

几个注意点：

- `index: 31` 要挑段 0 里没用过的号（目前用到 30），算出来编号就是 `31`；
- `subject: db.req` 和 db 其它几行**必须一模一样**。现在 db 所有请求共用一个主题，靠消息里的 `meta.type`（也就是编号）分派给不同处理函数，**不需要为新消息新开一个 NATS 主题**；
- 同段位里 `transport / app / subject / group_scoped` 这几栏必须整段一致，想给某一条换传输方式或换主题，就得把同一段位所有条目一起改；
- `app: db` 这个名字必须在 `config.yml` 的 `service_types` 里登记过。

**第 2 步：C++ 枚举同步加一行**

打开 `cpp_services/contracts/message_type.h`：

```cpp
MT_Player_Bag_Get = 31,
```

数字必须和账本算出来的完全一致。

**第 3 步：Go 常量同步加一行**

打开 `go_services/internal/common/msgids/msgids.go` 的常量区：

```go
TypePlayerBagGet = 31
```

如果加了新段位，还要在文件顶部的 `SegmentXxx` 常量区补一行；同时在 `msgids_test.go` 的清单对照表里补一条，让测试帮你盯着两边别漂移。

**第 4 步：如果数据格式是新的，改 proto 并重新生成**

在对应功能域的 proto 里（例如玩家业务数据放 `resource/proto/player/player_data.proto`）加上你的消息体，比如：

```protobuf
message PlayerBagGetReq {
  uint64 player_id = 1;
}
```

然后跑生成脚本：

```bash
# Windows
resource\proto\proto.bat
# Linux
bash resource/proto/proto.sh
```

**千万不要手改 `cpp_services/protobuf/` 和 `go_services/protobuf/` 里的文件**，那些都是机器生成的，下次生成会被覆盖。

**第 5 步：接收方注册处理函数**

- **C++（db）**：打开 `cpp_services/server/db/app/nats_handlers/nats_handlers.cpp`，在 `Register()` 里多调一次 `RegisterShardTypeHandler(...)`，把 `MT_Player_Bag_Get` 和你的处理函数挂上；如果这条消息需要按玩家 ID 分片，顺手在 `DbRequestKey` 里补上提取 key 的逻辑。
- **Go**：在模块的 `Init()` 里，用 `d := deps.Nats.NewDispatcher()` 建分发器，`d.Register(msgids.TypePlayerBagGet, m.handleXxx)`，再 `deps.Nats.HandleDispatcher(msgids.SubjectDbReq, deps.Config.NatsQueueGroup, d)` 挂到同一个主题上。

**第 6 步：发送方调用**

- **Go 发**：`m.calls.Call(ctx, msgids.SubjectDbReq, msgids.TypePlayerBagGet, body)`，记得把编号传进去，别传 0。
- **C++ 发**：用 `nats::Any("db", "req")` 拼主题，带上 `ForwardMeta(MT_Player_Bag_Get, ...)` 发 Request。

**第 7 步：如果是客户端直接发的消息**

还要去 `cpp_services/server/gateway/app/handlers/handlers.cpp` 加一句 `net->Listen(MT_..., ...)` 让网关认这个编号。转发目标不用手写，网关按 `message_ids.yml` 自己查。

---

### 场景 B：给 game / scene / mail / chat 加新消息

套路完全一样，只有两点不同：

1. 编号按段位算，比如 game 的新消息就是 `40003`（段 4、序号 3），scene 是 `50003`，以此类推；
2. `message_ids.yml` 里这一行的 `transport / app / subject / group_scoped` 要和**同段位其它行完全一致**。比如段 4 全是 `transport: tcp, app: game, group_scoped: true`，新行也照抄。

段位起点常量（如 `MT_Segment_Game_Begin = 40000`）在 `message_type.h` 里已经写好了，不用动。

---

### 加消息速查表

| 文件 | 改什么 | 什么时候必须改 |
|---|---|---|
| `resource/config/message_ids.yml` | 加一行编号 + 路由规则 | **每次都要** |
| `cpp_services/contracts/message_type.h` | 加 `MT_xxx = 编号` | C++ 用到就要 |
| `go_services/internal/common/msgids/msgids.go` | 加 `TypeXxx = 编号` | Go 用到就要 |
| `go_services/internal/common/msgids/msgids_test.go` | 清单对照表补一条 | 加了 Go 常量时 |
| `resource/proto/<domain>/*.proto` | 加消息体，再跑 `proto.bat` / `proto.sh`（新增文件同步 `cpp_services/protobuf/CMakeLists.txt`） | 数据结构是新的时 |
| 接收方业务代码 | 注册编号 → 处理函数 | **每次都要** |
| 发送方业务代码 | 调用时带上编号 | **每次都要** |
| `cpp_services/server/gateway/app/handlers/handlers.cpp` | `net->Listen(...)` | 客户端直接发的消息 |
| `tests/fixtures/nats_subjects.yml` | 新增 subject 命名形态时补契约 | 只有新建主题形态时 |

> 关于 NATS 主题怎么起名、多 Worker 怎么分片、广播有哪些坑，另看 `docs/NATS_ROUTING.md`。

---

## 三、怎么加一个新服务类型

服务类型就是给每个进程分配一个**编号（APP_TYPE）**，这个编号直接决定它的端口段。
目前 1~7 已经占了，新服务从 **8** 开始往后排，**不能复用老编号**。

端口是自动算的，公式：

```
端口 = port_bases[端点类型] + APP_TYPE × 100 + (实例号 - 1)
```

比如新服务拿 `APP_TYPE = 8`、实例号 1：

| 端点类型 | 基数 | 算出来 |
|---|---|---|
| tcp | 11000 | 11800 |
| http（C++ admin 自带） | 20000 | 20800 |
| admin | 30000 | 30800 |
| go_http（Go 服务） | 18000 | 18800 |

不用手工去配端口，只要编号不撞车就不会冲突。

### 所有服务都要做的共同步骤

**第 1 步：登记 APP_TYPE 编号**

- `cpp_services/contracts/app_types.h`：加 `APP_PAY = 8`（假设新服务叫 pay），并把 `APP_MAX = APP_PAY`；
- `cpp_services/runtime/app/types.cpp`：在 `AppTypeMgr` 构造函数里加 `_names.insert(std::make_pair(APP_PAY, "pay"));`；
- `go_services/internal/common/appconst/app_type.go`：加 `AppPay = 8`，并把 `AppMax = AppPay`。

**第 2 步：告诉配置系统有这个服务**

打开 `resource/config/config.yml`：

```yaml
service_types:
  8: { name: pay, kind: go, kinds: [go_http] }   # C++ 服务就写 kind: cpp，kinds: [tcp, admin]

instances:
  pay: [1]

# 只有 C++ 服务需要写 worker（几个工作线程）
worker:
  pay: 2
```

**第 3 步：告诉启动工具和管理面板有这个服务**

打开 `tools/services.json`，照着 chat 那块加一条：

```json
{
  "name": "pay",
  "title": "pay · 支付（Go）",
  "category": "登录与业务",
  "app_type": 8,
  "kind": "go",
  "exe": "pay-server",
  "kinds": ["go_http"]
}
```

这个文件是 `quick_start.py`、`server_panel.py`、`gen_deploy` 共用的服务清单，加了之后一键启动面板就认识新服务了。

**第 4 步：更新启动脚本的预设**

- `start_process.bat`：在 `-s` 那一串 `if /i` 里加一个分支，比如 `pay` → `pay-server.exe`、`APP_TYPE_VALUE=8`、`GO_SVC=1`（C++ 服务则填 `pay_server.exe`，不设 `GO_SVC`）；
- `tools/quick_start.py` 顶部的 `LAYOUT`：在 `instances:` 里加 `pay: [1]`。

**第 5 步：如果要给它分配消息段位**

段位 8 及以后是预留的。比如 pay 用段 8：

- `resource/config/message_ids.yml` 加一段：
  ```yaml
  # ---- 段 8：pay（NATS 队列组，不限组） ----
  - { segment: 8, index: 1, name: pay_create_order, proto: PayCreateOrderReq, transport: nats, app: pay, subject: gb.pay.cmd.create_order }
  ```
  同段位的 `transport / app / subject / group_scoped` 要保持一致；
- `cpp_services/contracts/message_type.h` 加 `MT_Segment_Pay_Begin = 80000` 和 `MT_Pay_CreateOrder = 80001`；
- `go_services/internal/common/msgids/msgids.go` 加 `SegmentPay = 8`、`TypePayCreateOrder = 80001`，以及主题常量 `SubjectPayCreateOrder = "pay.cmd.create_order"`；
- 如果使用新的 subject 命名形态，同步 `tests/fixtures/nats_subjects.yml`。

**第 6 步：想让监控也看到它（可选，Linux 部署时）**

- `deploy/prometheus/prometheus.yml` 加一个 target 并打上 `instance_name: pay1` 标签；
- `deploy/grafana/promtail-config.yml` 加一个 `static_configs` 采集 `logs/pay/`；
- 看板的 `$app` / `$instance` 变量会自动列出新服务，不用改面板。

---

### 加一个 Go 服务（以 pay 为例）

Go 服务不用写 CMake，照抄 mail 就行，一共 3 个新文件 + 1 处 Makefile：

**1. 进程入口 `go_services/cmd/pay/main.go`**

```go
package main

import (
	"fmt"
	"os"

	"gbserver/go_services/internal/common/appconst"
	"gbserver/go_services/internal/common/lifecycle"
	"gbserver/go_services/internal/modules/pay"
)

func main() {
	if err := lifecycle.Run(appconst.AppPay, pay.New); err != nil {
		fmt.Fprintln(os.Stderr, "启动失败:", err)
		os.Exit(1)
	}
}
```

**2. 业务模块 `go_services/internal/modules/pay/pay.go`**

照抄 `go_services/internal/modules/mail/mail.go`：

- `Name()` 返回 `"pay"`；
- `Init(deps module.Deps)` 里做两件事：
  - 挂在 NATS 上收消息：
    ```go
    d := deps.Nats.NewDispatcher()
    d.Register(msgids.TypePayCreateOrder, m.handleCreateOrder)
    _, err := deps.Nats.HandleDispatcher(msgids.SubjectPayCreateOrder, deps.Config.NatsQueueGroup, d)
    ```
  - 挂 HTTP 接口（如需）：`deps.HTTP.Mux().HandleFunc("POST /api/v1/pay/create", m.handleHTTPCreate)`。

公共的命令行参数、配置加载、日志、metrics、优雅退出、etcd 注册都由 `lifecycle.Run` 包办了，不用自己写。

**3. 编译入口 `go_services/Makefile`**

`SERVICES := login mail chat` 改成 `SERVICES := login mail chat pay`，再加一个：

```makefile
build-pay:
	go build -trimpath -o $(BIN_DIR)/pay-server$(EXT) ./cmd/pay
```

编译产物是 `go_services/bin/pay-server.exe`，正好和 `tools/services.json` 里的 `exe` 对应。

**4. 启动验证**

```bash
python tools/quick_start.py plan     # 先看端口有没有冲突
python tools/quick_start.py start -b # 起服务
python tools/quick_start.py check    # 看 /healthz、/readyz
```

---

### 加一个 C++ 服务（以 raid 为例，APP_TYPE = 9）

C++ 服务要多写一点，但 `scene_server` 就是现成模板，照着复制改名字即可。

**1. 建目录 `cpp_services/server/raid/`**（结构与 scene 一致：服务根 `CMakeLists.txt` + `main.cpp`，`core/`、`app/` 两个模块目录，每个分片再占一个子目录）

| 文件 | 照抄谁 | 改什么 |
|---|---|---|
| `main.cpp` | `cpp_services/server/scene/main.cpp` | `SceneApp` 改成 `RaidApp`，错误日志前缀改 `raid_server` |
| `CMakeLists.txt` | `cpp_services/server/scene/CMakeLists.txt` | `gb_add_server(scene)` 改成 `gb_add_server(raid)` |
| `core/raid_core.cppm` | `cpp_services/server/scene/core/scene_core.cppm` | 核心逻辑模块主接口（分片按需建 `core/<分片>/` 子目录） |
| `app/raid_app.cppm` | `cpp_services/server/scene/app/scene_app.cppm` | 装配模块主接口，聚合 `export import :application;` 等分片 |
| `app/application/application.cppm` | `cpp_services/server/scene/app/application/application.cppm` | 声明 `RaidApp`，继承 `ServerApp`，按需重写 `OnInit()` / `OnServerInit()` / `CreateWorkerLogic()` |
| `app/application/application.cpp` | `cpp_services/server/scene/app/application/application.cpp` | 写自己的初始化逻辑（比如路由策略、分片构建） |
| `app/application/application-worker_logic.cpp` | `cpp_services/server/scene/app/application/application-worker_logic.cpp` | 在 `OnStartup()` 里注册 TCP/NATS 消息处理函数 |

`ServerApp` 已经帮你做好：命令行 `-t/-i/-r/-e/-g/-w`、按配置创建多个 Worker、注册 Router、启动 TCP 监听、加载 Lua、优雅退出。

**2. 挂到构建系统**

在根目录 `CMakeLists.txt` 末尾加一行：

```cmake
add_subdirectory(cpp_services/server/raid)
```

**3. Lua 入口**

建 `script/server/raid/main.lua`（内容可参考 `script/server/scene/main.lua`）。按服务名自动推导，不用改配置；要换入口才在 `config.yml` 的 `lua.entry` 里写。

**4. 注册消息处理**

- TCP 消息：在 Worker 的 `OnStartup()` 里 `NetworkManager::Instance()->Listen(MT_xxx, ...)`；
- NATS 消息：`NatsManager::Instance()->RegisterShardTypeHandler(subject, queue, 当前槽位, type, handler, key_of)`，多 Worker 时按槽位分别注册；
- 例子可以直接看 `cpp_services/server/scene/app/application/application-worker_logic.cpp` 和 `cpp_services/server/db/app/nats_handlers/nats_handlers.cpp`。

**5. 编译和启动**

```bash
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
python tools/quick_start.py start -b
```

---

## 四、最容易踩的坑（血泪清单）

1. **编号改了含义或复用老编号**：绝对不行。老客户端/老进程发来的旧编号会被新代码当新业务执行，而且 C++ 和 Go 混跑时更难查。废弃就标 `deprecated: true`。
2. **只改了账本，忘了改 C++ 枚举或 Go 常量**：两边数字对不上，请求发出去没人认。加完消息把三处对着看一眼。
3. **同一段位的路由字段写得不一样**：启动直接报「同段位路由字段不一致」。要换传输或主题，整段一起换。
4. **改了 proto 没重新生成**：`cpp_services/protobuf/` 是生成物，手改没用，而且改动会被覆盖。
5. **新增主题但没改 `tests/fixtures/nats_subjects.yml`**：C++ 和 Go 的 subject 单测会各写各的，联调时才发现拼出来的主题不一样。
6. **C++ 和 Go 新旧版本混跑**：协议变更后必须全量重编、一起重启。只重启一边，另一边还按老主题/老编号收发，会莫名其妙超时。
7. **APP_TYPE 复用老号**：端口段会撞车，而且 etcd 注册、监控标签都会串。永远往后排新号。
8. **忘了 `tools/services.json`**：代码能编译，但 `quick_start.py` 和管理面板不认识新服务，起不来也管不了。

---

## 五、改完怎么确认真的好了

```bash
# 1. C++ 编译 + 单测
cmake --build --preset conan-debug --parallel
build/Debug/Debug/bin/gb_tests.exe "[unit]"

# 2. Go 单测
go -C go_services test -count=1 ./...

# 3. 启动前先看端口展开有没有撞车
python tools/quick_start.py plan

# 4. 起服务、巡检
python tools/quick_start.py start -b
python tools/quick_start.py status
python tools/quick_start.py check

# 5. 想跑全链路自测（登录 + 网关 echo）
python tools/quick_start.py check --robot

# 6. 停服务
python tools/quick_start.py stop
```

更细的 NATS 主题规范和分片规则，看 `docs/NATS_ROUTING.md`；服务启动参数和端口公式的细节，看 `docs/SCRIPTS.md` 和 `docs/ARCHITECTURE.md`。
