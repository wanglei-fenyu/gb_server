# 启动与部署脚本

想干某件事该敲哪条命令、命令背后做了什么、报错看哪里，这一篇说清楚。
配置字段和端口规则看 [配置说明](../res/config/README.md)，从零部署看 [全流程教程](DEPLOY_GUIDE.md)。

Windows 用 `.bat`，Linux / macOS 用 `.sh`；文中 `python` 在 Linux 上换成 `python3`。
脚本会自动切到仓库根目录，不过从仓库根执行最省事。

## 0. 先选脚本

| 我想做什么 | 用这个 | 看哪节 |
|---|---|---|
| 生成/补全 `.env` | `tools/init_env.sh`（Windows `tools\init_env.bat`） | 下面第 1 节 |
| 本机起一整套（7 类服务各 1 个） | `start_all.bat` / `start_all.sh` | [2](#2-一键起整套start_all) |
| 开多实例（比如 2 game + 2 gateway） | 改 `tools/quick_start.py` 顶部 `LAYOUT`，跑 `quick_start.sh` | [3](#3-自定义多实例quick_start) |
| 只启/停某一个进程 | `start_process.bat -s <服务> -t Debug` | [4](#4-只起一个start_process) |
| 用图形界面启停、看日志、改分组 | `server_panel.bat` / `./server_panel.sh` | [5](#5-图形面板server_panel) |
| 停掉所有服务 | `stop_all.bat` / `stop_all.sh` / `quick_start.sh stop` | [6](#6-停服务) |
| 把服务打包成能拷去别的机器的目录 | `python tools/gen_deploy.py ...` | [7](#7-打包部署目录gen_deploypy) |
| 编译、生成 protobuf、生成开发证书 | `build.*`、`res/proto/proto.*`、`tools/gen_dev_certs.*` | [8](#8-构建与生成脚本) |
| 巡检端口、查依赖方向、跑测试、全链路自测 | `check_health.py`、`check_deps.py`、`run_tests.py`、`start_robot.*` | [9](#9-自测与巡检) |

## 1. 启动前要知道的 4 件事

### 1.1 每个启动脚本都传 4 个参数

```text
-t <APP_TYPE>    服务类型：1=db, 2=game, 3=scene, 4=gateway, 5=login, 6=mail, 7=chat
-i <实例号>      1..100，每类服务都从 1 开始编号
-r <res 目录>    资源目录，里面要有 config/config.yml
-e <.env 路径>   敏感信息（IP、口令、token、中间件地址），默认 res/config/.env
```

启动脚本会自动填好这四项，你平时不用管。**如果直接运行 exe**，记得把 `-r` 和 `-e` 写全，
不然 C++ 会按当前目录找配置，找不到就退出。

`.env` 不用手写：在仓库根运行 `./tools/init_env.sh`（Windows `tools\init_env.bat`）即可，
它会从 `.env.example` 生成/补全 `.env`（含 `GB_ADVERTISE_IP`、随机 `GB_ADMIN_TOKEN`），
并同步写 `deploy/prometheus/secrets/admin_token`。可以重复执行，不会覆盖已有有效值。

### 1.2 端口是算出来的

```text
端口 = port_bases[类型] + APP_TYPE × port_stride + (实例号 - 1)
```

当前 `res/config/config.yml`：`port_stride: 100`，`port_bases` 为 tcp=11000、http=20000、admin=30000、go_http=18000。
启动时会把整张端口表展开并检查不冲突，冲突直接启动失败。实例 1 的端口：

| 服务 | 业务 TCP | admin | 业务 HTTP | Go http |
|---|---|---|---|---|
| db1 | 11100 | 30100 | 20100 | — |
| game1 / game2 | 11200 / 11201 | 30200 / 30201 | — | — |
| scene1 / scene2 | 11300 / 11301 | 30300 / 30301 | — | — |
| gateway1 / gateway2 | 11400 / 11401 | 30400 / 30401 | — | — |
| login1 / mail1 / chat1 | — | — | — | 18500 / 18600 / 18700 |

### 1.3 两个 IP 别混用

- `GB_BIND_IP`：只决定监听在哪个网卡上，可以填 `0.0.0.0`。
- `GB_ADVERTISE_IP`：别的进程和客户端要连你用的地址，**必须是本机真实可达 IP**。
  填 `0.0.0.0` 启动会报错，或者客户端连不上。

### 1.4 日志在哪

统一写在仓库根的 `logs/<服务名>/`：

```text
logs/game/game1_20261226_173000.log          # 服务自己的日志
logs/game/game2_20261226_173000.console.log  # quick_start -b 收集的控制台输出
```

- 文件名是 `<服务名><实例号>_<启动时间>.log`，按大小轮转。
- `quick_start -b` 会给同批进程注入同一个时间戳，文件名好对。
- 想换日志根目录用 `GB_LOG_ROOT`。

## 2. 一键起整套：`start_all`

```bat
start_all.bat                    :: 默认 Debug、实例号 1
start_all.bat -t Release
```

```bash
./start_all.sh
./start_all.sh -t Release
```

- 顺序拉起 7 个进程：db → game → scene → gateway → login → mail → chat。
- Windows 每个进程开一个窗口（标题带端口）；Linux 放后台，pid 记在 `.pids`。
- Go 服务没编译时打印 `[SKIP]` 和编译命令，不会默默失败。
- **`-i 2` 会把所有服务都传实例号 2**，不是只多开 game。如果 `config.yml` 的 `instances`
  只有 `[1]`，它们会因为查不到端口直接退出。要多开某几类请用下一节 `quick_start`。

## 3. 自定义多实例：`quick_start`

改 `tools/quick_start.py` 顶部的 `LAYOUT` 两段就够了：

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

- `instances` 决定每类开哪些实例号、端口表；`groups` 决定哪些 game / gateway 是一组
  （`weight` 越大分到的流量越多）。
- **两处要一起改**：只改 `instances` 不把新实例写进 `groups`，进程能起但不会接玩家。
- 服务名、可执行文件名、分类等不在脚本里写死，来自 `tools/services.json`。

```bat
quick_start.bat plan                 :: 只打印展开后的实例和端口，先确认再启动
quick_start.bat                      :: 启动
quick_start.bat status               :: 看状态
quick_start.bat check --robot        :: 巡检，并追加上一次全链路自测
quick_start.bat stop                 :: 停掉本次启动的实例
```

```bash
./quick_start.sh plan
./quick_start.sh start -b
```

常用选项：

| 选项 | 含义 |
|---|---|
| `-t Debug\|Release` | 构建类型，默认 Debug |
| `-b` | 后台运行，控制台输出写到 `logs/<服务名>/*.console.log`；Windows 不加则每个实例开窗口 |
| `-o DIR` | 生成目录，默认 `tools/quickstart`（已 gitignore，可随便删） |
| `-e` / `-c` | 源 `.env` / `config.yml`，默认取 `res/config/` 下 |
| `--delay` | 相邻实例启动间隔，默认 0.3 秒 |
| `--robot` | 只在 `check` 时生效 |

它实际做的事：

1. 校验布局（服务名、实例号、组内成员都在 `instances` 里、每个实例只属于一个组、端口不冲突）。
2. 把 `instances` / `groups` 写进生成目录自己的 `res/config/config.yml`，**不改仓库里的配置**；
   同时复制 `.env`、`message_ids.yml`。Lua 脚本不复制，`lua.dir` 直接指回 `script/`。
3. 按公式算出每个实例的端口和参数，依次拉起进程，pid 记到 `<out>/.pids.json`。

`stop` 只认 `.pids.json`，不读布局和配置，所以就算 `LAYOUT` 改坏了也能先停掉进程。

## 4. 只起一个：`start_process`

```bat
start_process.bat -s game -t Debug
start_process.bat -s gateway -t Debug -i 2
```

```bash
./start_process.sh -s login -t Debug -e res/config/.env
```

| 选项 | 作用 |
|---|---|
| `-s` | 预设服务名：`db / game / scene / gateway / login / mail / chat` |
| `-n` + `-a` | 直接填 exe 名并指定 APP_TYPE（不常用） |
| `-t` | `Debug` 或 `Release`，Windows 不传会问 |
| `-i` | 实例号，默认 1 |
| `-e` | `.env` 路径，默认 `res/config/.env` |

常驻进程的 Lua 入口默认是 `server/<服务>/main.lua`；主线程 Worker 走通用入口 `common/main_worker.lua`
（可用 `config.yml` 的 `lua.main_entry` 改）。Go 服务不加载 Lua。

## 5. 图形面板：`server_panel`

不想对着一排黑窗口，可以直接双击 `server_panel.bat`（Linux `./server_panel.sh`），
会打开一个本地页面 `http://127.0.0.1:8899/`，能启停、看状态和日志、巡检、增删单个实例、改分组。

面板和 `quick_start.py` 共用布局、pid 表和巡检逻辑，两边可以混着用。
完整说明见 [启服面板手册](PANEL.md)。

## 6. 停服务

```bat
stop_all.bat                 :: 按 exe 名杀进程
quick_start.bat stop         :: 按 .pids.json 停本次启动的实例
```

```bash
./stop_all.sh                :: 按 .pids 发 TERM，15 秒后还在的再 KILL
```

- `taskkill /F` 不走优雅关闭，想看完整的退出流程，去对应窗口按 `Ctrl+C`。
- `stop_all.bat` 是按 exe 名结束进程，**会停掉本机所有同名服务**；同时跑了多套部署时，用各自的
  `.pids.json` 停（`quick_start.sh stop` 或生成目录里的 `stop_all.sh`）。

## 7. 打包部署目录：`gen_deploy.py`

生成一个可以整体拷到别的机器的目录：配置、exe、每个实例的启动脚本、一键启停脚本。

```bash
python3 tools/gen_deploy.py \
  --db 1 --game 2 --scene 1 --gateway 2 --login 1 --mail 1 --chat 1 \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin \
  --out deploy_prod --force
./deploy_prod/start_all.sh
```

| 选项 | 含义 |
|---|---|
| `--<服务名> N` | 每类服务开几个实例；一个都不传时默认 3 个 login |
| `--service NAME:N` | 通用写法，可写多次 |
| `--out` | 输出目录，默认 `deploy/`；建议用 `deploy_prod` 这类新目录，别覆盖仓库自带的 `deploy/` |
| `--config` / `--env` | 源配置，默认取 `res/config/` 下 |
| `--bin-dir` / `--go-bin-dir` | C++ / Go 可执行文件目录 |
| `--platform` | `auto` / `windows` / `linux` |
| `--link` / `--force` | 用软链代替拷贝 / 允许写入非空目录 |

生成出来的目录长这样：

```text
deploy_prod/
  res/config/config.yml          # 按实例数重写了 instances
  res/config/.env
  res/config/message_ids.yml     # C++ 启动必需
  script/                        # Lua 脚本
  db1/ game1/ game2/ ...         # 每个实例一个目录：exe + .env + start 脚本
  start_all.bat|sh  stop_all.bat|sh
  README.md                      # 这套部署的端口清单和启停命令
```

注意：生成器只管每类开几个，不解析原来的分组。如果开的 game / gateway 和源 `groups` 对不上，
它会把所有 game / gateway 合并成 1 组并在 README 里说明；需要多组就手工改
`deploy_prod/res/config/config.yml`，或者直接用 `quick_start`（它管的才是分组）。

## 8. 构建与生成脚本

| 脚本 | 用法 | 说明 |
|---|---|---|
| `build.bat` | `build.bat [rebuild]` | Windows 构建；要在 VS 的 x64 命令行里跑 |
| `build.sh` | `./build.sh [venv路径] [rebuild]` | Linux 构建 |
| `conan_install.bat/.sh` | `--clean` | 安装 Conan 依赖；bat 默认 `msvc_debug_pr`，sh 默认 `clang_debug_pr` |
| `res/proto/proto.bat/.sh` | — | 同时生成 C++ 和 Go 的 protobuf 代码 |
| `res/proto/proto_go.bat/.sh` | — | 只生成 Go 侧 |
| `res/proto/proto_to_lua.py` | — | 生成 Lua 侧协议绑定 |
| `tools/gen_dev_certs.bat/.sh` | — | 生成开发测试证书到 `res/ssl/`，不要提交，不能上生产 |

构建参数见 [构建说明](../cmake/README.md)、profile 见 [Profiles](../profiles/README.md)。

## 9. 自测与巡检

```bash
python3 tools/check_health.py --json                    # 检查所有 C++ admin 端口
python3 tools/check_deps.py --strict                    # 模块依赖方向检查
python3 tests/scripts/run_tests.py all                  # 全部测试套件
cd go_services && go test ./... && go vet ./...
./start_robot.sh -n 3                                   # 全链路自测：注册→登录→选 gate→进 game
```

| 工具 | 作用 | 常用参数 |
|---|---|---|
| `tools/check_health.py` | 逐个 admin 端口查 `/healthz`、`/livez`、`/readyz`、`/metrics`、`/version` | `--ports` 默认从 `config.yml` 展开；`--json` 方便脚本解析 |
| `tools/check_deps.py` | 防止下层模块引用上层模块 | `--strict` 有违规返回 1 |
| `tests/scripts/run_tests.py` | 按顺序跑测试套件 | `all` 或指定 `unit`、`microbench` 等 |
| `start_robot.bat/.sh` | 全链路自测，全通过打印 PASS 返回 0 | `-i` 实例号、`-n` 消息条数 |

两个提醒：

- `check_health.py` 的 token 查找顺序：`--token` → `--token-file` → `GB_ADMIN_TOKEN` →
  `deploy/prometheus/secrets/admin_token` → `res/config/.env`。都没找到会跳过需要鉴权的项并给 WARN。
- Go 的探针挂在 `go_http` 端口上，返回 `{code,msg}` 而不是 C++ admin 的 `{status}`，
  **不要把 Go 端口传给 `check_health.py --ports`**。要一起查用 `quick_start.sh check`。

## 10. 三个最常见流程

**本机跑一套看看**

```bash
./start_all.sh
python3 tools/check_health.py --json
./start_robot.sh -n 3
./stop_all.sh
```

**开多实例（2 game + 2 gateway）**

```bash
# 先改 tools/quick_start.py 顶部的 LAYOUT：instances 和 groups 都要写两个
./quick_start.sh plan      # 看一眼展开结果
./quick_start.sh start -b
./quick_start.sh check --robot
./quick_start.sh stop
```

**打包部署到别的机器**

```bash
./build.sh
python3 tools/gen_deploy.py --db 1 --game 2 --scene 1 --gateway 2 --login 1 --mail 1 --chat 1 \
  --out deploy_prod --force
./deploy_prod/start_all.sh
```

## 11. 常见问题

| 现象 | 原因 / 处理 |
|---|---|
| `start_all -i 2` 后有些进程直接退出 | 所有服务都被传了 `-i 2`，但 `instances` 只有 `[1]`。多开用 `quick_start` |
| 新加的 game / gateway 起了却不接玩家 | 只改了 `instances` 没改 `groups`，新实例不在任何组里 |
| 报 `message_ids.yml 解析失败` | 资源目录缺 `message_ids.yml`；手工拼目录要自己带上 |
| 日志里 `link closed 0.0.0.0` 或 `session is null` | `GB_ADVERTISE_IP` 填了通配地址或没填，改成真实 IP |
| `gen_deploy` 生成的多实例全挤在一组 | 这是它的默认行为；要分组请手工改生成目录的 `config.yml` 或用 `quick_start` |
| `check_health.py` 检查 Go 端口全失败 | Go 端口不能传给 `check_health.py`，用 `quick_start.sh check` |
| `stop_all.bat` 把别的部署也停了 | 它按 exe 名杀进程；多套并行时用各自的 `quick_start.sh stop` |
| `.bat` 报 `'status' 不是内部或外部命令` | 中文 Windows 的 cmd 按 GBK 解析，`.bat` 里只能写英文/ASCII，注释也别写中文 |
| 找不到日志 | 现在统一在项目根 `logs/<服务名>/`，旧的 `log4/` 可以删 |

相关文档：[全流程教程](DEPLOY_GUIDE.md)、[工具说明](../tools/README.md)、
[配置说明](../res/config/README.md)、[运维手册](operations/README.md)、[测试手册](../tests/README.md)。
