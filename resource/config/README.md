# 运行配置（resource/config）

一句话：**`.env` 存敏感信息，`config.yml` 存结构，`${KEY}` 把两者连起来**。
口令、IP、密钥、URL 不写进 `config.yml`，只在 `.env` 里维护一份（C++ 与 Go 服务共用）。

## 目录里有什么

| 文件 | 作用 | 入库 |
|---|---|---|
| `.env.example` | 敏感信息模板，列出全部 `GB_*` / `SVC_*` 键，值为空或占位 | ✅ |
| `.env` | 实际值（口令、IP、token、URL），**不入库**，由 `.gitignore` 忽略 | ❌ |
| `config.yml` | 结构配置：端口表、实例表、服务类型表、中间件段、日志、会话、Lua、`virtual_nodes` | ✅ |
| `message_ids.yml` | 消息编号清单（C++ / Go 共用唯一事实来源）：`message_stride`、每条消息的编号与路由字段 | ✅ |

启动时通过 `-r <res_path>` 指定资源根目录，程序读 `<resource>/config/config.yml` 与 `<resource>/config/.env`。
部署生成器 `tools/gen_deploy.py` 会按实例数量重写 `instances:` 段，并为每个实例生成专属 `.env`。
工具脚本（`quick_start` / `server_panel` / `gen_deploy` / `init_env`）的 `-e` / `--env` 除本地路径外，
也支持远端主机上的 `.env`：`[user@]host:/abs/path`、`[user@]host:~/path` 或 `ssh://[user@]host[:port]/abs/path`
（走系统 `ssh`，详见 [tools/README.md](../../tools/README.md)）。

## 取值规则（C++ / Go 完全一致）

1. **进程环境变量优先**，`.env` 兜底（容器 / CI 注入同名变量即可覆盖文件中的值；也可不放 `.env` 直接注入）
2. `config.yml` 的值用 `${KEY}` 引用 `.env`；支持递归展开（最多 8 层）
3. 缺 key 立即 **fail-fast**，错误信息含 `config.yml: <yml 路径> 引用了未定义的键 ${KEY}`
4. `file:PATH` 仍可作为 Docker secrets 通道（见 [通用工具 config_value](../../cpp_services/base/misc/README.md)）
5. 历史 `env:VAR` 写法保留兼容，等价于 `${VAR}`

首次使用：

```bash
# 方式一：脚本生成/补全（Linux 用 init_env.sh，Windows 用 init_env.bat）
tools/init_env.sh --host-ip 192.168.31.186     # 自动补默认值、生成 token、同步 Prometheus admin_token
# 方式二：手动复制后编辑
cp resource/config/.env.example resource/config/.env
# 填入 GB_ADMIN_TOKEN（≥16 字符）、GB_PG_PASSWORD、GB_REDIS_PASSWORD、各 HOST / URL，
# 以及 GB_ADVERTISE_IP（本机真实可达 IP，不能是 0.0.0.0）
```

`.env` 里 `GB_ADMIN_TOKEN` 为空或短于 16 字符时进程启动失败；`db_server` 还要求 PG / Redis 口令非空。
`GB_CLUSTER` 为必填集群标识（`^[a-z][a-z0-9_]{0,30}$`，不得为 NATS 保留词 `broadcast/group/all`，如 `win_dev` / `linux_dev`），
被 `config.yml` 的 `cluster: "${GB_CLUSTER}"` 引用并校验；它统一决定 NATS subject `<cluster>.*` 与队列组 `<cluster>-<svc>-svc`、
etcd `/<cluster>/services|groups/...`、Redis `<cluster>:*`、MongoDB 库 `<cluster>_<库名>`、PostgreSQL schema `<cluster>`。
`GB_BIND_IP` 只用于 socket 监听（可填 `0.0.0.0`）；`GB_ADVERTISE_IP` 是其他进程连接、etcd 注册、
下发给客户端的 gate 地址，必须是具体可达 IP，填通配地址会在配置校验阶段直接 fail-fast。
`start_process.bat/.sh` 启动前会检查 `.env` 是否存在。

## config.yml 主要段落速查

```yaml
cluster: "${GB_CLUSTER}"          # 集群标识（必填）：Windows / Linux 各用各的集群名，隔离五件套顶层前缀
bind_ip: "${GB_BIND_IP}"          # 监听地址，可为 0.0.0.0（不再区分 Windows / Linux）
advertise_ip: "${GB_ADVERTISE_IP}" # 对外宣告地址：互连 / etcd 注册 / 下发给客户端，必须具体可达
port_stride: 100                  # 每类服务预留 100 个端口
port_bases:                       # 按端点类别分带，彼此不重叠（共 5 种类别，见 config.yml 注释）
  tcp: 11000
  kcp: 12000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:                    # 键 = 连续 APP_TYPE；kinds = 该类监听的端点
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, kcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }
instances:                        # 每类服务要启动的实例号（从 1 开始）
  db: [1]  game: [1, 2]  scene: [1, 2]  gateway: [1, 2]  login: [1]  mail: [1]  chat: [1]
worker:                           # 每个 C++ 服务的逻辑 Worker 数量（1..64，缺省 1），改了要重启该服务
  db: 2
  game: 4
  scene: 2
  gateway: 4
thread_pool: {}                   # 抢占式线程池（重度计算），按服务名配置；未列出/0 = 该服务不启动
                                  # 例：thread_pool: { scene: 2 }（只给 scene 配 2 条，gateway 不写则不启动）
admin:    { token: "${GB_ADMIN_TOKEN}" }
pgsql:    { host: "${GB_PG_HOST}", port: "${GB_PG_PORT}", ... }   # schema 统一取顶层 cluster（GB_CLUSTER）
redis:    { host: "${GB_REDIS_HOST}", password: "${GB_REDIS_PASSWORD}", ... }
mongodb:  { host: "${GB_MONGO_HOST}", password: "${GB_MONGO_PASSWORD}", ... }  # 可选：host 为空 = 不启用
nats:     { url: "${GB_NATS_URL}", ... }
etcd:     { url: "${GB_ETCD_URL}" }
session:  { ttl_sec: 86400 }
login:    { rate_limit: { login_ip: { max: 30, window: 1m }, login_user: { max: 10, window: 1m }, register_ip: { max: 10, window: 1m } } }
log:      { level: info, dir: logs, ... }   # 落盘 logs/<服务名>/<服务名><实例号>_<时间戳>.log
lua:      { watch: false, debug: false, dir: ../script, entry: "", main_entry: "" }
```

> 每一项的**可选值、取值范围、默认值和例子**都写在 `config.yml` 的段注释里（例如 `log.level`、
> `thread_pool`、`worker`）；`...` 表示此处省略，完整键以 `config.yml` 为准。
> `.env.example` 列出了全部 `GB_*` / `SVC_*` 键及可选覆盖项。

### 各段详细说明去哪查

| 段 | 文档 |
|---|---|
| `log:` | [日志模块](../../cpp_services/base/log/README.md) |
| `lua:` | [Lua 与热重载](../../cpp_services/component/script/README.md)（脚本分层见 [script/README.md](../../script/README.md)） |
| `worker:` / `thread_pool:` | [Worker 与线程模型](../../cpp_services/runtime/worker/README.md)（线程池指标见 [可观测模块](../../cpp_services/base/observability/README.md)） |
| `admin:` / `port_bases.admin` | [可观测模块 admin 管理面](../../cpp_services/base/observability/README.md) |
| `pgsql:` / `redis:` / `mongodb:` / `nats:` / `etcd:` | [中间件模块](../../cpp_services/component/middleware/README.md) |
| `session:`、token 规则 | [安全模块](../../cpp_services/base/security/README.md) |
| `login.rate_limit:` | [Go 服务使用手册](../../go_services/USAGE.md)（`max: 0` 关闭对应限流） |
| `message_ids.yml`（编号 + 段位路由） | [NATS 消息路由](../../docs/NATS_ROUTING.md#8-新增服务--新增事件怎么加) |
| 端口总表、发布与排障 | [运维手册](../../docs/operations/README.md) |
| 分层与依赖守卫 | [工具手册](../../tools/README.md) |

## 端口公式

```
port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
```

- `app_type` 为 C++ `cpp_services/runtime/app/types.h` 中的连续 `APP_TYPE` 枚举值（1..64，0=APP_None 不占端口块），
  C++ 与 Go 服务使用同一张端口表
- `kind` ∈ `tcp / kcp / http / admin / go_http`（`kcp` 是 scene 的可靠 UDP 客户端直连端点）；每类服务在 `service_types.<type>.kinds` 中声明自己监听哪些端点
- `instance_id` **从 1 开始**（1..100），每一类服务都独立编号，同类中第 N 个实例端口依次 +1；
  因不同服务类型之间隔着 `port_stride=100`，**无需手工排端口，也不会跨类型撞车**
- 加载器会展开全部 `(app_type, kind, instance_id)` 并校验：**端口全局唯一**、
  `app_type` 必须是 1..64、`instances` 里的服务名必须在 `service_types` 登记，冲突直接 fail-fast
- 新增一种服务类型：在 `service_types` 登记一行（键 = 新的 `app_type`，`kinds` 写它监听的端点），
  并同步在 `tools/services.json` 加一条；启服脚本、部署生成器和面板都从 `services.json` 读服务清单，
  `quick_start.py` 会核对两边的名字和 `kinds` 是否一致，详见 [新增一种服务类型](../../tools/README.md#新增一种服务类型改-toolsservicesjson)

单实例（instance_id = 1）端口：

| 进程 | APP_TYPE | 业务 TCP | 业务 HTTP | admin（GB_BIND_IP，默认 0.0.0.0） |
|---|---|---|---|---|
| db_server (APP_DB) | 1 | 11100 | 20100 | 30100 |
| game_server (APP_GAME) | 2 | 11200 | — | 30200 |
| scene_server (APP_SCENE) | 3 | 11300 | — | 30300 |
| gateway_server (APP_GATEWAY) | 4 | 11400 | — | 30400 |
| login-server (APP_LOGIN, Go) | 5 | — | 18500 (`go_http`) | — |
| mail-server (APP_MAIL, Go) | 6 | — | 18600 (`go_http`) | — |
| chat-server (APP_CHAT, Go) | 7 | — | 18700 (`go_http`) | — |

例如 `gateway` 三个实例：`11400/30400`、`11401/30401`、`11402/30402`；
`scene` 三个实例：`11300/30300`、`11301/30301`、`11302/30302`。

> admin 监听 `GB_BIND_IP`（默认 `0.0.0.0`）；生产环境请用防火墙/内网限制，或改成回环 + SSH 隧道，不要直接暴露公网。

## 多实例部署

`tools/gen_deploy.py` 按每类服务从 1 开始的实例号生成目录与端口清单（已保证全局无冲突）：

```
deploy/
  resource/config/config.yml       # instances: 段按实例数重写；不含 groups（分组走启动脚本里的 -g / -w）
  resource/config/.env             # 共用敏感信息
  resource/config/message_ids.yml  # C++ 运行时必需，从源配置目录复制
  script/                     # Lua 脚本（对应 config.yml 的 lua.dir: ../script）
  login1/  login-server(.exe)  .env  start.sh|start.bat
  login2/  ...
  start_all.sh|start_all.bat   # 一键全启（按 db → game → scene → gateway → login → mail → chat）
  stop_all.sh|stop_all.bat     # 一键关闭
  README.md                    # 端口清单与启停/巡检说明
```

```bash
python tools/gen_deploy.py --login 3                    # 3 个 login
python tools/gen_deploy.py --service gateway:2 --platform linux
# C++ 与 Go exe 目录不同时分别指定，一次生成含 Go 的完整部署目录
python tools/gen_deploy.py --login 3 --scene 1 --mail 1 --chat 1 \
    --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin
```

exe 路径由 `--bin-dir`（C++，默认 `build/Debug/Debug/bin`）与 `--go-bin-dir`（Go，默认依次查 `--bin-dir` 和 `go_services/bin`）指定，
生成器会把 exe 拷贝/链接到各实例目录。C++ 与 Go 服务统一带
`-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <resource>`（Go 侧仍支持 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 覆盖）。
Linux 的 `start_all.sh` 会把子进程 pid 写入 `.pids`，收到 `Ctrl+C` / `SIGTERM` 时向全部实例转发 `SIGTERM`（最多等 15s 后兜底 KILL）；
`stop_all.sh` 据此优雅关闭。端口参数由生成器从 `config.yml` 的 `port_stride` / `port_bases` 读取并校验与 `service_types` 一致，
不与配置漂移。详见 [工具手册](../../tools/README.md)。

## 需要注意

- 修改 `config.yml` / `.env` 需要重启进程；只有 Lua 脚本逻辑支持热重载。
- `message_ids.yml` 是消息编号与段位路由的唯一事实源：每条消息自带的
  `transport / app / subject / group_scoped` 就是网关转发规则，`app` 名由 `config.yml` 的
  `service_types` 反查成 APP_TYPE 数字，不手填；`message_stride` 只在清单一份。
- `virtual_nodes` 只在 `config.yml` 一份，是一致性 hash 选组的**静态精度系数**
  （每份组权重的虚拟节点数）；组权重本身由 etcd 在线 game 实时聚合，这个系数不能跟着变，
  否则环重插会让已定组玩家漂移。
- 启动时清单自校验：跨进程段位（segment ≥4）字段完整、同段位内路由规则一致、
  `app` 已在 `service_types` 登记；配歪了直接启动失败。加一条消息只需在清单加一行。
- 配置非法（缺 key、坏 YAML、非法级别/布尔/大小、路径穿越、端口越界或冲突）在启动阶段 fail-fast。
- 旧 `server_config.xml` / `nats_config.xml` 已删除，`UIR_TYPE` 的 win/linux 区分也已取消。
