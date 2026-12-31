# 工具与第三方源码（tools）

一句话：**构建/开发用的辅助脚本和随仓库携带的第三方源码**，不参与主服务器业务逻辑编译。

## 目录里有什么

| 路径 | 作用 |
|---|---|
| `gen_dev_certs.sh` / `.bat` | 生成**开发/测试用** CA + server + client 证书（SAN 含 `localhost/127.0.0.1`，默认 825 天） |
| `init_env.sh` / `.bat`（逻辑 `init_env.py`） | 从 `.env.example` 生成/补全 `resource/config/.env`（也可直接补远端主机上的 `.env`）：补 `GB_ADVERTISE_IP` 等默认值（含共享开发 NATS / etcd / PG / Redis / MongoDB 连接）、清理模板遗留 `SVC_NAME`/`SVC_NATS_QUEUE`、占位 token 自动换随机值、同步 `deploy/prometheus/secrets/admin_token`；可重复执行 |
| `conan/` | Conan 相关辅助文件 |
| `protoc` / `protoc.exe` | protobuf 编译器，用来从 `resource/proto/*.proto` 生成 `cpp_services/protobuf/msg.pb.{h,cc}` |
| `luasocket/` | LuaSocket 源码（LuaPanda 调试器依赖 `socket.core`） |
| `utf8.py` | 源码编码辅助脚本 |
| `check_deps.py` | 模块依赖方向检查（防劣化守卫） |
| `services.json` | 服务目录：工具链认识的服务类型清单（名字、app_type、exe、cpp/go、端点类别、分类、分组），见下面「新增一种服务类型」 |
| `service_catalog.py` | 读取并校验 `services.json`，`quick_start` / `gen_deploy` / `server_panel` 共用 |
| `env_source.py` | `.env` 来源解析（本地路径 / 远端 ssh）；`quick_start` / `server_panel` / `gen_deploy` / `init_env` 共用，见下面「远端主机上的 .env」 |
| `gen_deploy.py` | 生成多实例部署目录（`config.yml` / `.env` / `message_ids.yml` / `script/` / exe / 启动脚本） |
| `quick_start.py` | 改顶部 LAYOUT 的 instances / groups 后启动任意多实例（plan/start/status/check/stop）；groups 只是布局便签，用于生成 game/gateway 的 `-g` 和 game 的 `-w`，不写进 config.yml。启动后会校验 pid 与端口监听，偶发没起来的实例自动补起；进程/端口探测实现也供面板复用。生成目录默认 `tools/quickstart`（已加入 `.gitignore`，可随时删），用法见 [启动与部署脚本手册](../docs/SCRIPTS.md#3-自定义多实例quick_start) |
| `server_panel.py` | 本地启服面板后端（`127.0.0.1:8899`）：状态探测、单实例/整批启停、日志尾部、巡检、布局配置、单实例增删、分组编辑，用法见 [启服面板手册](../docs/PANEL.md) |
| `panel_ui/index.html` | 面板前端单页，无外部依赖 |
| `profiles/` | 面板里另存的布局配置（`<名字>.yml`），第一次保存时才创建 |
| `check_health.py` | 一键巡检所有进程的 admin 探针 / metrics / version |

> 所有启动 / 部署脚本（含根目录 `start_all.*` / `quick_start.*` / `build.*` 与本目录工具）的
> 统一速查见 [**启动与部署脚本手册**](../docs/SCRIPTS.md)。

## 最常用的：生成开发证书

```bash
tools/gen_dev_certs.sh     # Windows: tools\gen_dev_certs.bat
```

生成物落在 `resource/ssl/`，该目录下的 `*.key/*.crt/*.csr/*.srl/*.pem` 已被 `.gitignore` 忽略，
**禁止入库**。说明见 [resource/ssl/README.md](../resource/ssl/README.md)。

> ⚠️ 旧证书与旧口令 `fengyu` 曾进入 Git 历史，需要人工轮换；生产证书应由部署系统在部署期注入，
> 不要用这个脚本生成生产凭据。见 [安全模块](../cpp_services/base/security/README.md)。

## 远端主机上的 `.env`（ssh）

`quick_start.py`、`server_panel.py`、`gen_deploy.py`、`init_env.py` 的 `.env` 参数（`-e` / `--env`）
除了本地路径，也可以直接写远端主机上的文件，统一由 `env_source.py` 走系统 `ssh` 读写：

```bash
# scp 风格（推荐）：[user@]host:/绝对路径 或 [user@]host:~/相对路径
192.168.31.186:~/workspace/gb_server/resource/config/.env
fys@192.168.31.186:/home/fys/workspace/gb_server/resource/config/.env
# URL 风格：ssh://[user@]host[:port]/绝对路径（可显式指定端口）
ssh://fys@192.168.31.186:22/home/fys/workspace/gb_server/resource/config/.env
```

- `quick_start` / `server_panel` / `gen_deploy`：从远端拉取 `.env` 内容再物化到生成目录；
  `quick_start` 和面板会把内容缓存到生成目录的 `.env.remote`（每次执行 `start` 重新拉取）。
- `init_env.py`：读取远端 `.env`、按 `.env.example` 补全缺失键（如新加的 `GB_MONGO_*` / `GB_PG_*` / `GB_REDIS_*`）后原子写回；
  若远端路径是 `<根>/resource/config/.env`，还会同步写 `<根>/deploy/prometheus/secrets/admin_token`。
- `host` / `user` / `port` 可写在 `~/.ssh/config` 里，命令里只保留 `host:~/...` 即可复用别名。
- 远端连接复用当前终端的 `ssh`：交互场景会正常提示输入密码；面板等无终端场景请配置密钥或 ssh-agent 免密。
- 本地 Windows 盘符路径（`C:\...` / `D:/...`）不会被误判为远端。

```bash
# 直接补全远端 186 上的 .env（例如远端缺新键导致启动 fail-fast）
python tools/init_env.py --env 192.168.31.186:~/workspace/gb_server/resource/config/.env
# 用远端 .env 起本地服务
python tools/quick_start.py start -e 192.168.31.186:~/workspace/gb_server/resource/config/.env
# 用远端 .env 生成部署包
python tools/gen_deploy.py --login 3 --out deploy_prod --force \
    --env 192.168.31.186:~/workspace/gb_server/resource/config/.env
```

## 重新生成 protobuf 代码

`resource/proto/<domain>/*.proto` 改动后跑 `resource/proto/proto.sh`（Windows `proto.bat`）：
脚本递归收集全部 `.proto`，C++ 生成到 `cpp_services/protobuf/<domain>/<name>.pb.{h,cc}`
（include 根 `cpp_services/protobuf`，用 `#include "auth/auth.pb.h"` 这类按域引入），
Go 生成到 `go_services/protobuf/<name>.pb.go`（仍是单一 `msgpb` 包）。
只生成 Go 用 `resource/proto/proto_go.sh`（Windows `proto_go.bat`）。
C++ 生成文件由 `gb_proto` 静态库编译（见 [构建配置](../cmake/README.md)）；
Go 生成物由 `go_services/go.mod` 管理，见 [Go protobuf 生成物](../go_services/protobuf/README.md)；
源 proto 的目录归属见 [resource/proto/README.md](../resource/proto/README.md)。

## 多实例部署生成：`gen_deploy.py`

按 `port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`
为每一类服务从 1 开始编号（按类型自动分块、互不冲突），
生成 `config.yml`（`instances:` 段）、共用 `.env`、`message_ids.yml`、`script/`、每个实例目录
（exe + 专属 `.env` + 启动脚本）和端口清单。敏感信息只在 `.env`，yml 用 `${KEY}` 引用，
与 C++ / Go 加载器语义一致。`config.yml` 不再包含分组配置，分组直接生成到各实例启动脚本的 `-g` / `-w`：
默认全部 game / gateway 在组 1、权重 1，可用 `--group` / `--weight` 或 `--group-plan` / `--weight-plan` 逐台指定。

```bash
python tools/gen_deploy.py --login 3                     # login1 / login2 / login3
python tools/gen_deploy.py --service login:3 --service gateway:2 --platform linux
python tools/gen_deploy.py --login 3 --out deploy_prod --bin-dir build/Debug/Debug/bin --force
# C++ 与 Go exe 在不同目录时，分别指定，一次生成全部服务
python tools/gen_deploy.py --login 3 --gateway 1 --scene 1 --mail 1 --chat 1 \
    --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin --out deploy_prod --force
```

| 参数 | 说明 |
|---|---|
| `--login N` / `--gateway N` / `--scene N` / `--game N` / `--db N` / `--mail N` / `--chat N` | 各类服务的实例数（不给参数默认 `--login 3`） |
| `--service NAME:N` | 通用写法，可重复，覆盖同名快捷参数 |
| `--out DIR` | 输出目录，默认 `deploy/` |
| `--config` / `--env` | 源 `config.yml` / `.env`（默认 `resource/config/` 下）；`--env` 也支持远端 `host:/path` 或 `ssh://user@host[:port]/path` |
| `--bin-dir DIR` | **C++** 可执行文件目录（默认 `build/Debug/Debug/bin`） |
| `--go-bin-dir DIR` | **Go** 可执行文件目录；不指定时依次查 `--bin-dir` 与 `go_services/bin` |
| `--platform windows\|linux` | 决定 exe 后缀与启动脚本格式（默认按当前系统） |
| `--group N` | 生成的 game / gateway 都带 `-g N`（默认 1） |
| `--weight N` | 生成的 game 都带 `-w N`（默认 1，每台 game 的机器权重） |
| `--group-plan SVC:G1,G2,...` | 按实例号逐台指定组号，如 `--group-plan game:1,1,2 --group-plan gateway:1,1,2` |
| `--weight-plan SVC:W1,W2,...` | 按实例号逐台指定 game 权重，如 `--weight-plan game:1,3,1` |
| `--link` / `--force` | exe 用符号链接 / 允许覆盖非空输出目录 |

> 生成器把 exe 拷贝（或 `--link` 符号链接）到各实例目录，启动脚本使用 `%~dp0<exe>` / `$DIR/<exe>`；
> 只要 `--bin-dir` / `--go-bin-dir` 找得到，无需手工把 Go exe 拷进 C++ 构建目录。
> `port_stride` / `port_bases` 从源 `config.yml` 读取，并校验 `service_types` 的 `name` / `kinds`
> 与 `tools/services.json` 一致，端口参数不会与配置漂移；`--<服务名> N` 快捷参数也是按
> `services.json` 生成的，加了新服务后自动可用。

生成物示例（`--login 3`）：

```
deploy/
  resource/config/config.yml   # instances: login: [1, 2, 3]
  resource/config/.env         # 共用敏感信息
  login1/ login-server(.exe)  .env  start.sh|start.bat
  login2/ ...   login3/ ...
  start_all.sh|start_all.bat   # 一键全启（按推荐顺序）
  stop_all.sh|stop_all.bat     # 一键优雅关闭
  README.md               # 实例端口清单、启停与巡检说明
```

C++ / Go 服务的启动脚本统一带 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <resource>`，
Go 服务同时设置 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 供配置加载使用。
Linux 的 `start_all.sh` 把子进程 pid 写入 `.pids` / `.start_all.pid`，收到 `Ctrl+C` / `SIGTERM`
即向全部实例转发 `SIGTERM`（最多等 15s 后兜底 `KILL`）；`stop_all.sh` 据此精确关闭，
不会误杀其它部署目录的同名进程。Windows 的 `stop_all.bat` 用 `taskkill /F`（控制台程序无法优雅 TERM，
需要四阶段关闭请在各窗口按 Ctrl+C）。详见 [配置说明](../resource/config/README.md)。

## 新增一种服务类型：改 `tools/services.json`

`tools/services.json` 是工具链认识「服务有哪些类型」的唯一入口。`quick_start.py`、`gen_deploy.py`
和启服面板（左列分类、添加弹窗、分组编辑）都从它读，不再各自写死一份服务表。加新服务时：

1. 把可执行文件编出来（C++ 放 `build/<类型>/<类型>/bin`，Go 放 `go_services/bin`），记下
   `app_type` 和要监听的端点类别。
2. 在 `resource/config/config.yml` 的 `service_types` 加一行（键就是新的 `app_type`，`kinds` 要和下面一致）；
   用到新的端点类别时在 `port_bases` 里补基准端口。需要走消息路由的，在 `message_ids.yml`
   登记新段位/消息（清单即唯一路由表，不再有 `message_routes`）；
   C++ 侧还要实现对应的服务逻辑，见 [配置说明](../resource/config/README.md)。
3. 在 `tools/services.json` 的 `services` 数组里加一条对象。
4. `python tools/quick_start.py plan` 会校验两边是否对齐；重启面板后新服务自动出现在左列、
   添加实例弹窗和分组页签（进程已经在跑的话要重启面板进程才能读到新目录）。

| 字段 | 必填 | 说明 |
|---|---|---|
| `name` | 是 | 服务名，和 `service_types.name`、`instances` 的键一致 |
| `app_type` | 是 | 连续 `APP_TYPE` 枚举值，和 `service_types` 的键一致，1..64 且不能和其他服务重复 |
| `exe` | 是 | 可执行文件名，不带目录和 `.exe`（`db_server`、`login-server` 这样） |
| `kind` | 是 | `cpp` 或 `go`，决定去哪个构建目录找 exe |
| `kinds` | 是 | 监听的端点类别数组：`tcp` / `http` / `admin` / `go_http`，必须和 `service_types.<type>.kinds` 一致 |
| `title` | 否 | 面板里显示的名字（如 `db · 数据库`），默认同 `name` |
| `category` | 否 | 面板左列分类标题，按第一次出现的顺序排，默认「其它」 |
| `grouped` | 否 | `true` 表示这个服务要归属某个 group，启动时按 LAYOUT 的 groups 便签生成 `-g`（game 再生成 `-w`）；成员键就是服务名（现在只有 `game` / `gateway`） |
| `watch_groups_of` | 否 | 保留兼容字段，可留空：etcd 发现是实时的，分组/成员变化不再需要连带重启其它服务 |

数组顺序就是启动顺序（也是面板里的显示顺序）。`max_instance_id` 默认 100，和 C++ / Go 加载器的上限一致。

> 分组不再写进 `config.yml`：`grouped` 服务的 layout groups 只是布局便签，启动时变成 `-g` / `-w`
> 参数，由 db 从 etcd 在线 game 的 `-w` 实时汇总组权重；所以 `grouped` 目前只对 `game` / `gateway` 有意义。
> 以后新增分组型服务，要同时支持 C++ 的 `-g` 注册键和对应选址/转发逻辑。
> 不参与分组的新服务（例如 match、rank 这类）只需要加 JSON 和 `service_types` 两处。

## 运维巡检：`check_health.py`

对每个 admin 端口依次检查 `/healthz`、`/livez`、`/readyz`（免鉴权）与
`/metrics`、`/version`（Bearer），只用 Python 标准库、跨平台。
**默认端口按 `resource/config/config.yml` 动态展开**（`port_bases.admin` + `app_type * port_stride` + 实例号 - 1，
多实例自动覆盖并标注 `login1` 等实例名），解析不到配置才回退到单实例内置值：

```bash
python tools/check_health.py                         # 默认 = config.yml 全部实例的 admin 端口
python tools/check_health.py --ports 30400,30401,30402,30300,30200,30100
python tools/check_health.py --token-file deploy/prometheus/secrets/admin_token --json
```

token 取值顺序：`--token` > `--token-file` > `GB_ADMIN_TOKEN` 环境变量 >
`deploy/prometheus/secrets/admin_token` > `resource/config/.env` 的 `GB_ADMIN_TOKEN`。
退出码 `0` 全通过、`1` 有 FAIL、`2` 参数错误；适合放 cron / systemd timer / CI 冒烟。
完整接入方式见 [全流程教程·运维检测](../docs/DEPLOY_GUIDE.md)。

## 分层依赖检查：`check_deps.py`

`cpp_services/` 的物理目录就是依赖层次，源码里的模块名前缀与目录一一对应（见
`cpp_services/CMakeLists.txt` 顶部说明）。这个脚本用静态扫描守住两件事：

```bash
python tools/check_deps.py              # 报告：落层违规 + 越层 import
python tools/check_deps.py --strict     # 出现违规返回 1，适合放 pre-commit / CI
```

1. **落层**：每个 `.cppm/.cpp` 声明的模块前缀必须与所在目录层一致
   （如 `base/` 下只能是 `gb.base.*`，`runtime/` 下只能是 `gb.runtime.*`）；
2. **方向**：模块 `import` / `export import` 的目标层不得高于源文件所在层。

分层（低层不得依赖高层）：

| 层 | 目录 | 模块前缀 | target |
|---|---|---|---|
| L0 | `base/` | `gb.base.*` | `gb_base` |
| L1 | `contracts/` | `gb.contracts` | `gb_contracts` |
| L2 | `net/` `script/` `middleware/` | `gb.net.*` / `gb.script.*` / `gb.middleware.*` | `gb_net` / `gb_script` / `gb_mw_*` |
| L3 | `runtime/` | `gb.runtime.*` | `gb_runtime` |
| L4 | `assembly/` | `gb.assembly.*` | `gb_assembly` |
| L5 | `server/` | `gb.server.<svc>.*` | 各服务 core/app |

> 现状：194 个模块文件，落层违规 0、越层 import 0、严格模式通过。
> 新增文件放在哪一层、起什么模块名，跑一次 `--strict` 即可确认；它防的是"放错层 / 反向依赖"，
> 与 CMake 的 target 链接约束（`target_link_libraries`）共同构成两层守卫。

## 需要注意

- `tools/luasocket/` 是第三方源码目录，里面自带 `README`，不要手动改。
- `socket.core` 只在开发模式（`debug=true`）被 `Worker::SetupScript` 加载，用于 LuaPanda 调试器；
  生产沙箱下不加载，见 [Lua 与热重载](../cpp_services/component/script/README.md)。

## 相关文档

- [开发证书说明](../resource/ssl/README.md)
- [构建脚本与 profiles](../cmake/README.md)、[Conan profiles](../profiles/README.md)
- [运维手册](../docs/operations/README.md)
