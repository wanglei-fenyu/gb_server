# 启动与部署脚本

这里说明仓库里的 `.bat` / `.sh` / `.py` 启动、停止、部署生成与巡检脚本怎么用。
先查第 0 节的表，再跳到对应小节。配置字段和端口规则看
[配置说明](../res/config/README.md)，完整的部署流程看 [从 0 到部署启动](DEPLOY_GUIDE.md)。

Windows 用 `.bat`，Linux / macOS 用 `.sh`；文中的 `python` 在 Linux 上换成 `python3`。
脚本会自己切到仓库根目录，不过从仓库根执行最省事。

## 0. 用哪个脚本

| 要做的事 | 用这个 | 小节 |
|---|---|---|
| 本机起停一整套服务（7 类各 1 个实例） | `start_all.bat` / `stop_all.bat`（Linux 用 `.sh`） | [2](#2-启动整套start_all) |
| 只启动或重启某一个进程 | `start_process.bat -s <名字> -t Debug` | [3](#3-启动单个start_process) |
| 改两个配置段就起任意多实例 | `quick_start.bat` + `tools/quick_start.py` | [4](#4-多实例快速启动quick_start) |
| 不开黑窗口，用一个面板启停、看日志、切布局 | `server_panel.bat`（Linux `./server_panel.sh`） | [4.1](#41-用面板启停server_panel) |
| 跑注册、登录、选 gate、进 game 的完整自测 | `start_robot.bat` | [8](#8-验证与巡检) |
| 生成一套能拷到别的机器跑的部署目录 | `python tools/gen_deploy.py ...` | [6](#6-部署生成gen_deploypy) |
| 编译、装依赖、生成 protobuf、开发证书 | `build.*`、`conan_install.*`、`res/proto/*` | [7](#7-构建与辅助脚本) |
| 巡检端口、依赖方向检查、跑测试 | `tools/check_*.py`、`tests/scripts/run_tests.py` | [8](#8-验证与巡检) |

## 1. 所有启动脚本共用的约定

### 1.1 四个启动参数

```text
-t <APP_TYPE>     服务类型数值：1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat
-i <实例号>       1..100，每类服务都从 1 开始编号
-r <res 目录>     资源根，里面要有 config/config.yml；启动脚本默认传仓库里的 res
-e <.env 路径>    敏感信息（口令、IP、token、中间件地址），启动脚本默认传 res/config/.env
```

启动脚本都会把这四项显式传给进程，不需要自己拼。直接运行可执行文件时要注意：
`-i` 默认 1；`-e` 默认是 `config.yml` 同目录下的 `.env`；`-r` 不给的话，C++ 会按当前目录去找
`config/config.yml`，所以手动跑 exe 时最好把 `-r` 和 `-e` 写全。

### 1.2 端口怎么算

```text
port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
```

`res/config/config.yml` 现在是 `port_stride: 100`，`port_bases: tcp=11000, http=20000, admin=30000, go_http=18000`。
启动时会展开整张端口表并检查全局唯一，冲突直接启动失败。实例 1 的端口：

| 服务 | tcp | admin | http | go_http |
|---|---|---|---|---|
| db1 | 11100 | 30100 | 20100 | — |
| game1 / game2 | 11200 / 11201 | 30200 / 30201 | — | — |
| scene1 | 11300 | 30300 | — | — |
| gateway1 / gateway2 | 11400 / 11401 | 30400 / 30401 | — | — |
| login1 / mail1 / chat1 | — | — | — | 18500 / 18600 / 18700 |

### 1.3 两个 IP 别混用

- `GB_BIND_IP` 只用于 socket 监听，可以填 `0.0.0.0` 或 `::`。
- `GB_ADVERTISE_IP` 是给别的进程连接、写进 etcd、下发给客户端用的地址，必须是本机真实可达的 IP。
  填 `0.0.0.0` 启动会失败，或者客户端连不上。

配置项的优先级和 `${KEY}` 展开规则见 [配置说明](../res/config/README.md)。

### 1.4 日志落在哪（项目根 `logs/`）

C++（包括 Lua 脚本）、Go 服务以及 `quick_start -b` 收集的控制台输出都写到项目根的
`logs/<服务名>/` 下，不再写 `log4/` 或 `res/log4/`：

```text
logs/
  db/       db1_20261226_173000.log
  game/     game1_20261226_173000.log
            game2_20261226_173000.log
  gateway/  gateway1_20261226_173000.log
  login/    login1_20261226_173000.log
  ...
  game/     game2_20261226_173000.console.log    # quick_start -b 时收集的 stdout/stderr
```

- 文件名是 `<服务名><实例号>_<YYYYMMDD_HHMMSS>.log`，时间戳取进程启动时间，一次启动一个文件，按大小轮转。
- 每条日志带 `文件名:行号`。Lua 日志的文件名和行号由 Lua C API 取，生产沙箱关掉 `debug` 库也不影响。
- `config.yml` 的 `log.dir` 默认是 `logs`。C++ 用 `-r` 指向的 res 目录的上一级作为项目根，
  Go 用 `config.yml` 所在位置（`<根>/res/config/config.yml`）往上级推，两边得到同一个根。
  相对路径都按这个项目根解析，不依赖进程的当前目录。
- `GB_LOG_ROOT` 可以改日志根目录，`GB_LOG_STAMP` 可以指定文件名里的时间戳。
  `quick_start.py` 启动时会同时注入这两个变量，让一批服务的文件名时间戳保持一致。
- `start_all` / `start_process` 不注入这两个变量，各进程按自己的启动时刻命名，文件名可能差几秒。

## 2. 启动整套：`start_all`

```bat
start_all.bat                     :: 默认 Debug、实例号 1
start_all.bat -t Release -i 1
```

```bash
./start_all.sh
./start_all.sh -t Release -i 1
```

- 按 db、game、scene、gateway、login、mail、chat 的顺序拉起 7 个进程。Windows 每个进程开一个 `cmd /k` 窗口；
  Linux 放后台并把 pid 写到 `.pids`、自身 pid 写到 `.start_all.pid`，收到 TERM 时转发给全部子进程。
- Go 的 `login-server` / `mail-server` / `chat-server` 不存在时会打印 `[SKIP]` 和编译命令，不会静默失败。
- 窗口标题是 `<服务名><编号>`，后面带主端口，例如 `game1 (admin 30200)`、`login1 (http 18500)`。
- 端口提示按 `config.yml` 实时计算，脚本里没有写死基准端口。
- 中间件（PG / Redis / NATS / etcd）连接失败时进程会自己重连，但中间件本身得先能用。

注意：`-i 2` 会给所有服务都传实例号 2，不是只多开 game 和 gateway。如果 `config.yml` 的 `instances`
只写了 `[1]`，进程查不到实例 2 的端口会直接退出。只想多开某几类服务，用下面的 `quick_start`。

## 3. 启动单个：`start_process`

```bat
start_process.bat -s game -t Debug
start_process.bat -s gateway -t Debug -i 2
start_process.bat -n game_server.exe -t Debug -a 2
```

```bash
./start_process.sh -s login -t Debug -e res/config/.env
```

| 选项 | 作用 |
|---|---|
| `-s, --server` | 预设服务名：`db / game / scene / gateway / login / mail / chat`，自动带出 exe 名和 APP_TYPE |
| `-n, --name` | 直接填 exe 名，配合 `-a` 指定 APP_TYPE |
| `-a, --app-type` | APP_TYPE 数值，只在 `-n` 模式下有用 |
| `-t, --type` | `Debug` 或 `Release`，Windows 下不传会交互询问 |
| `-i, --instance` | 实例号，默认 1 |
| `-e, --env` | `.env` 路径，默认 `res/config/.env` |

常驻进程的 Lua 入口按服务推导为 `lua.dir` 下的 `server/<service>/main.lua`，也可以用
`config.yml` 的 `lua.entry` 覆盖；Go 服务不加载 Lua。适合单独重启某个进程或本机排障。

## 4. 多实例快速启动：`quick_start`

改 `tools/quick_start.py` 顶部的 `LAYOUT` 就行：

```python
LAYOUT = """
instances:
  db:      [1]
  game:    [1, 2]
  scene:   [1]
  gateway: [1, 2]
  login:   [1]
  mail:    [1]
  chat:    [1]

groups:
  1: { weight: 1, game: [1, 2], gateway: [1, 2] }
"""
```

脚本认识哪些服务类型（服务名、`app_type`、可执行文件名、监听哪些端点、是否参与分组）不再写死在
脚本里，而是读 `tools/services.json`（见 [工具手册·新增一种服务类型](../tools/README.md#新增一种服务类型改-toolsservicesjson)）。
`groups` 里的成员键就是标了 `grouped: true` 的服务名（现在是 `game` / `gateway`），`weight` 越大
分到的流量越多。`read_port_config` 会顺带核对 `res/config/config.yml` 的 `service_types` 和它是否一致，
对不上直接报配置错误。

```bat
quick_start.bat                      :: 启动，等同于 start
quick_start.bat plan                 :: 只打印展开后的实例和端口
quick_start.bat status               :: 查看实例状态
quick_start.bat check --robot        :: 巡检，并追加一次全链路自测
quick_start.bat stop                 :: 停止本次启动的实例
```

```bash
./quick_start.sh plan
./quick_start.sh start -b
```

| 选项 | 含义 |
|---|---|
| `-t, --build-type` | `Debug` 或 `Release`，默认 `Debug` |
| `-o, --out` | 生成目录，默认 `tools/quickstart`（已加入 `.gitignore`，可随时删）；换一个目录可以同时跑第二套 |
| `-e, --env` / `-c, --config` | 源 `.env` / `config.yml`，默认取 `res/config/` 下的文件 |
| `-b, --background` | 后台运行，stdout/stderr 写到 `logs/<服务名>/<服务名><编号>_<时间戳>.console.log`；Windows 默认每个实例开新窗口 |
| `--delay` | 相邻实例的启动间隔，默认 0.3 秒 |
| `--robot` | 只在 `check` 时生效，追加 `start_robot` 等价的全链路自测 |

启动时会做这些事：

1. 检查 `LAYOUT`：服务名、实例号范围、重复实例号、`groups` 里的成员是否都在 `instances` 中、
   每个分组服务是否只属于一个组、端口是否冲突、`GB_ADVERTISE_IP` 是否可连接；
   同时核对 `config.yml` 的 `service_types`（名字、`kinds`）与 `tools/services.json` 一致。
2. 把 `instances` 和 `groups` 两段替换进生成目录的 `res/config/config.yml`，仓库里的
   `res/config/config.yml` 不会被改动。同时复制 `.env`、`message_ids.yml`；Lua 脚本不复制，
   生成配置里的 `lua.dir` 直接指回仓库的 `script/`（相对 `<out>/res` 的路径），改脚本立即生效。
3. 按公式算好每个实例的端口和参数，按顺序拉起进程，把 pid 记到 `<out>/.pids.json`。
4. 启动前给所有子进程注入 `GB_LOG_ROOT=<项目根>/logs` 和 `GB_LOG_STAMP=<本批时间戳>`。

Windows 默认模式下窗口标题是 `<服务名><编号> (端口)`，例如 `game2 (admin 30201)`。
实现上是用 `cmd /d /s /c "title ... && exe"` 包了一层，所以 `.pids.json` 记的是 cmd 的 pid，
`stop` 会用 `taskkill /F /T` 按进程树结束；`-b` 后台模式下记的是服务进程自己的 pid，
并且用 `CREATE_NO_WINDOW` 脱离当前控制台，关掉启动脚本的窗口不会把服务带走。

`instances` 和 `groups` 要一起改：`instances` 决定端口表，`groups` 决定 gate 连哪些 game、
db 选址在哪些 game 里挑。只改一处要么起不来，要么新实例不在任何组里，能启动但不会接玩家。
`stop` 只读取 `.pids.json`，不解析 `LAYOUT` 和配置，所以就算 `LAYOUT` 改坏了也能先停掉进程。

### 4.1 用面板启停：`server_panel`

不想对着 9 个控制台窗口，可以用面板：双击 `server_panel.bat`（Linux `./server_panel.sh`），
会弹出一个没有地址栏的 Edge 窗口，地址是 `http://127.0.0.1:8899/`。所有实例按核心 / 接入 /
登录与业务列在左边，右边是选中实例的状态、日志和巡检结果；服务进程以无窗口方式运行。
面板用的还是 `quick_start.py` 的布局、pid 表和巡检逻辑，`-o` 默认值也相同，所以面板和命令行
可以交替使用，状态是同一份。

单个实例也能在左列「＋ 添加实例」里直接加（比如加一个 game 3），选中实例后可以「删除实例」；
「分组」页签（或详情标题旁的「所属组」下拉）可以改组、改权重、新建/删除组，改完点保存才会生效。
面板会改写当前布局（`default` 就是本脚本的 `LAYOUT`），按需启动新实例并自动重启受分组影响的
db / gateway / game（换组时实例自己也会重启）。面板里也能直接改 `instances` / `groups` 另存成
`tools/profiles/<名字>.yml` 再切换，切换配置前要求先停掉全部实例。完整说明、接口和排错见
[启服面板手册](PANEL.md)。

## 5. 停止

```bat
stop_all.bat                     :: 按 exe 名 taskkill /F
quick_start.bat stop             :: 按 .pids.json 停本次启动的实例
```

```bash
./stop_all.sh                    :: 优先按 .pids 发 TERM，15 秒后还在的再 KILL
```

`taskkill /F` 不会走四阶段优雅关闭，要观察完整关闭流程就在各进程窗口按 `Ctrl+C`。
`quick_start` 在 Windows 窗口模式下停的是 cmd 整棵进程树；Linux 下先发 SIGTERM，1 秒后仍未退出的再 SIGKILL。

生成目录里的 `stop_all.sh` 按自己的 `.pids` 停，只影响这一套部署。生成目录的 `stop_all.bat` 和根目录的
`stop_all.bat` 一样是按 exe 名杀进程，会停掉本机所有同名服务，同时开多套部署时要留意。

## 6. 部署生成：`gen_deploy.py`

生成一个可以整体拷到别的机器的部署目录，里面包含配置、exe、每个实例的启动脚本和一键启停脚本。

```bat
python tools\gen_deploy.py --db 1 --game 2 --scene 1 --gateway 2 --login 1 --mail 1 --chat 1 --bin-dir build\Debug\Debug\bin --go-bin-dir go_services\bin --out deploy_prod --force
deploy_prod\start_all.bat
```

```bash
python tools/gen_deploy.py --login 3 --service gateway:2 --platform linux --out deploy_prod --force
./deploy_prod/start_all.sh
```

| 选项 | 含义 |
|---|---|
| `--<服务名> N` | 为 db / game / scene / gateway / login / mail / chat 各生成 N 个实例；一个数量都不传时默认生成 3 个 login |
| `--service NAME:N` | 通用写法，可以写多次，会覆盖同名的 `--<服务名>` |
| `--out` | 输出目录，默认 `deploy/`；建议用 `deploy_prod` 之类的新目录，不要覆盖仓库自带的 `deploy/` 监控配置 |
| `--config` / `--env` | 源 `config.yml` / `.env`，默认取 `res/config/` 下 |
| `--bin-dir` / `--go-bin-dir` | C++ / Go 可执行文件目录；`--go-bin-dir` 不传时依次查 `--bin-dir` 和 `go_services/bin` |
| `--platform` | `auto`、`windows` 或 `linux` |
| `--link` | 用符号链接代替拷贝 exe |
| `--force` | 允许写入非空目录 |

生成的结构：

```text
deploy_prod/
  res/config/config.yml        # instances 段按实例数重写
  res/config/.env              # 共用的敏感信息
  res/config/message_ids.yml   # 从源配置目录复制，C++ 启动必需
  script/                      # Lua 脚本，和 config.yml 的 lua.dir: ../script 对应
  db1/    <exe>  .env  start.bat|start.sh
  game1/  ...
  ...
  start_all.bat|start_all.sh   # 一键启动
  stop_all.bat|stop_all.sh     # 一键停止
  README.md                    # 这套部署的端口清单和启停命令
```

每个实例目录下的 `.env` 带 `GB_INSTANCE_ID`，启动脚本统一传 `-t <APP_TYPE> -i <实例号> -e <.env> -r <res>`，
并且开头会 `cd` 到脚本所在目录，从别的位置调用也能找到资源。

生成器只选择每类服务开几个实例，不解析源配置里的分组关系。如果生成的 game / gateway 实例和源
`config.yml` 的 `groups` 对不上（比如源里只有 `[1]`，这里开了 2 个），脚本会把 `groups` 合并成 1 组并包住
所有 game 和 gateway，同时在生成的 README 里注明。需要拆多个组时，手工改部署目录里的 `config.yml`，
或者直接用 `quick_start.py` 维护分组。

## 7. 构建与辅助脚本

| 脚本 | 用法 | 说明 |
|---|---|---|
| `build.bat` | `build.bat [rebuild]` | Windows 构建；带 `rebuild` 先清掉 `build/`。要在 VS x64 Native Tools 命令行里跑 |
| `build.sh` | `./build.sh [venv_path] [rebuild]` | Linux 构建，默认 venv 路径 `~/.venv` |
| `conan_install.bat/.sh` | `--clean`，`-- <额外的 conan 参数>` | 安装 Conan 依赖；bat 默认用 `msvc_debug_pr`，sh 默认用 `clang_debug_pr` |
| `res/proto/proto.bat/.sh` | — | 生成 C++ 和 Go 两边的 protobuf 代码 |
| `res/proto/proto_go.bat/.sh` | — | 只生成 `go_services/protobuf/*.pb.go` |
| `res/proto/proto_to_lua.py` | — | 生成 Lua 侧协议绑定 |
| `tools/gen_dev_certs.bat/.sh` | — | 生成开发/测试用证书到 `res/ssl/`，不能提交，也不能用于生产 |

构建参数和 profile 说明见 [构建配置](../cmake/README.md)、[profiles](../profiles/README.md)，
工具脚本的完整列表见 [工具手册](../tools/README.md)。

## 8. 验证与巡检

```bat
python tools\check_health.py --json
python tools\check_health.py --ports 30100,30200,30201,30300,30400,30401
python tools\check_deps.py --strict
python tests\scripts\run_tests.py all
build\Debug\Debug\bin\gb_tests.exe "[unit]" --reporter compact
cd go_services && go test ./... && go vet ./...
start_robot.bat -n 3
```

| 工具 | 作用 | 常用选项 |
|---|---|---|
| `tools/check_health.py` | 逐个 admin 端口检查 `/healthz`、`/livez`、`/readyz`、`/metrics`、`/version` | `--host`、`--ports`、`--token`、`--token-file`、`--timeout`、`--json`；不传 `--ports` 时从 `config.yml` 展开 admin 端口 |
| `tools/check_deps.py` | 检查模块依赖方向，防止低层引用高层 | `--strict` 有违规时返回 1，`--upward` |
| `tests/scripts/run_tests.py` | 按顺序跑测试套件，`all` 或指定 `unit`、`microbench` 等 | 见 [测试手册](../tests/README.md) |
| `start_robot.bat/.sh` | 全链路自测，全部通过时打印 PASS 并返回 0 | `-i` 实例号（决定 login 端口）、`-u`、`-p`、`-n` 消息条数、`-t` 超时 |

`check_health.py` 找 token 的顺序是：`--token`、`--token-file`、环境变量 `GB_ADMIN_TOKEN`、
`deploy/prometheus/secrets/admin_token`、`res/config/.env`。没有 token 时会跳过两个需要 Bearer 的检查并给出 WARN。

Go 服务的探针挂在 `go_http` 端口上，返回体是 `{code,msg}`，不是 C++ admin 端口的 `{status}`，
所以不要把 Go 端口传给 `check_health.py --ports`。`quick_start.bat check` 会把两种端口分开检查。

## 9. 三条常用流程

### 本机单套

```bat
start_all.bat
python tools\check_health.py --json
start_robot.bat -n 3
stop_all.bat
```

### 改 LAYOUT 开多实例

```bat
notepad tools\quick_start.py        :: 改顶部 LAYOUT 的 instances / groups
quick_start.bat plan                :: 先看展开结果
quick_start.bat                     :: 启动
quick_start.bat check --robot
quick_start.bat stop
```

### 生成独立部署目录

```bat
build.bat
python tools\gen_deploy.py --db 1 --game 2 --scene 1 --gateway 2 --login 1 --mail 1 --chat 1 --out deploy_prod --force
deploy_prod\start_all.bat
python tools\check_health.py --ports 30100,30200,30201,30300,30400,30401 --json
deploy_prod\stop_all.bat
```

如果开了多个 game / gateway，先看一眼生成目录 README 里有没有提示 `groups` 被合并；需要多组时手工改
`deploy_prod/res/config/config.yml`。完整的从零部署步骤见 [教程第 9.7 节](DEPLOY_GUIDE.md)。

## 10. 常见问题

| 现象 | 原因和处理 |
|---|---|
| `start_all.bat -i 2` 后 db、login 直接退出 | 所有服务都被传了 `-i 2`，但 `instances` 只有 `[1]`，查不到端口。多开请用 `quick_start` |
| 新加的 game 或 gateway 起来了却不接玩家 | 只改了 `instances` 没改 `groups`，新实例不在任何组里。两处保持一致 |
| C++ 报 `message_ids.yml 解析失败` | 资源目录缺 `message_ids.yml`。`quick_start` 和 `gen_deploy` 都会复制，手工拼目录时要自己带上 |
| `GameLinkManager: link closed 0.0.0.0` 或 `session is null` | `GB_ADVERTISE_IP` 是通配地址或没填，改成真实可达 IP |
| `gen_deploy.py` 生成的多 game 只在一个组里 | 生成器发现原 `groups` 覆盖不了新实例，已经合并成 1 组；要分组就手工改生成目录的 `config.yml` |
| `check_health.py` 检查 Go 端口全部失败 | Go 探针返回 `{code,msg}`，不能传给 `check_health.py`。用 `quick_start.bat check` |
| Windows 下 `stop_all.bat` 把别的部署也停了 | `stop_all.bat` 按 exe 名杀进程；同时跑多套时只用各自 PID 停（Linux 的 `stop_all.sh` 按 pid） |
| 同组开了 2 个 game，玩家却总落在 game1 | db 的 `CandidateNodes()` 目前不读 etcd 里上报的 load，`GameNode.load` 固定为 0，之后按实例号选最小的；gate 侧 `GateSelector` 是轮询，多个 gate 能分摊 |
| 找不到日志，或者日志散在 `log4/`、`res/log4/` | 现在统一写项目根 `logs/<服务名>/`；旧的 `log4/` 是历史目录，可以删。`quick_start -b` 的控制台输出在同目录的 `.console.log` |
| Lua 日志没有文件名和行号 | 旧实现用 `debug.getinfo`，生产沙箱（`lua.debug=false`）把 `debug` 置空后拿不到；现在改用 Lua C API，`%s:%#` 正常显示 |
| 巡检 `/metrics`、`/version` 报 WARN | 没找到 admin token，配置 `GB_ADMIN_TOKEN` 或用 `--token-file` |
| `.bat` 报 `'status' 不是内部或外部命令`，或注释里的文字被当命令执行 | 中文 Windows 的 cmd 用代码页 936，UTF-8 的中文注释会被按双字节拆错，`::` 里的 `|` 还会被当管道。仓库里的 `.bat` 必须保持纯 ASCII，用英文注释和提示；`.sh` 和 Python 不受影响 |
| etcd 里某个服务的注册值是纯字符串 `http://127.0.0.1:18600` | 这个 exe 是旧版本编译的，还在用旧的 `Register(key,value)`。重新编译对应的 Go 服务或 C++ 目标即可；统一后 `/gb/` 下的值都是 9 字段 JSON |

相关文档：[全流程教程](DEPLOY_GUIDE.md)、[工具手册](../tools/README.md)、
[配置说明](../res/config/README.md)、[运维手册](operations/README.md)、[测试手册](../tests/README.md)、
[Go 使用手册](../go_services/USAGE.md)。
