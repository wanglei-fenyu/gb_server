# 从 0 到部署启动 · 全流程教程

> **目标**：拿一台干净的开发机 / 服务器，从装依赖开始，到 4 个 C++ 服务进程 + Go 服务 +
> Prometheus 监控全部跑起来，并且能用脚本一键启动与巡检。
>
> **怎么读**：按第 1 → 9 章顺序做，每章都有「做什么 / 可照抄命令 / 验收标准」；
> 第 7 章专门讲**运维检测怎么配置**，第 9 章是最终的**脚本启动**。
> 只想看设计说明的，请回 [手册总索引](README.md)；本文只讲操作步骤。
>
> 命令前缀约定：`WIN` = Windows（cmd / PowerShell），`LINUX` = Linux（bash）。
> 本文命令在 Windows VS2026 与 Linux `192.168.31.186:~/workspace/gb_server` 双端实测过。

---

## 0. 全局地图

| 阶段 | 模块 | 关键产物 | 验收标准 |
|---|---|---|---|
| 1 | 环境准备 | 编译器 / Conan / CMake / Go / Docker | 自检命令全部有输出 |
| 2 | 编译构建 | `build/Debug/Debug/bin/*` | 5 个可执行文件 + `gb_tests` 存在 |
| 3 | 测试验收 | 测试报告 | 五套件全绿 |
| 4 | 中间件准备 | PG / Redis / NATS / etcd 容器 | `docker ps` 4 个 healthy |
| 5 | 配置 | `resource/config/.env` + `config.yml` | 启动不 fail-fast |
| 6 | 首次启动 | 单进程 | `/healthz` = 200 |
| 7 | **运维检测** | admin 探针 / 日志 / metrics / Prometheus / 告警 / Grafana 看板（可选） | `/targets` 全部 UP（单实例 7 个 / 多实例 10 个）、巡检脚本全 OK |
| 8 | 多实例部署 | `deploy/` 目录（生成器产物） | 端口清单无冲突 |
| 9 | **脚本启动** | `start_all.*` / `stop_all.*` | 一键拉起 + 一键巡检 + 优雅关闭 |

一句话架构：**`.env` 存敏感信息 → `config.yml` 用 `${KEY}` 引用并算端口 →
`gen_deploy.py` 生成实例目录 → `start_all.sh` 拉起 → `check_health.py` + Prometheus 盯着**。

---

## 1. 模块一：环境准备

### 1.1 依赖清单

| 依赖 | Windows | Linux | 检查命令 | 用途 |
|---|---|---|---|---|
| C++ 编译器 | VS2026（MSVC 14.52 / 19.5x） | Clang 22（或 GCC） | `cl` / `clang --version` | C++23 编译 |
| CMake | ≥ 3.28 | ≥ 3.28 | `cmake --version` | 构建 |
| Ninja | 随 VS / 单独装 | `ninja` | `ninja --version` | Conan preset 后端 |
| Python | 3.10+ | 3.10+（**必须 venv**） | `python --version` | Conan / 工具脚本 |
| Conan | 2.x | 2.x（装在 venv 里） | `conan --version` | 第三方依赖 |
| Go | 1.22+（可选） | 1.22+（可选） | `go version` | `go_services` |
| Docker | 可选 | 推荐 | `docker ps` | 中间件 + Prometheus |
| curl / jq | curl 自带 | curl、可选 jq | `curl --version` | 探针验证 |

> Windows 上 VS2026 **不把 `cl` 放系统 PATH**，必须在
> `x64 Native Tools Command Prompt for VS` 里操作，或先执行
> `call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64`。
> `build.bat` 已经替你做了这一步。

### 1.2 一键自检

```bat
:: WIN
where cl && cmake --version && ninja --version && python --version && conan --version
```

```bash
# LINUX
python3 -m venv ~/.venv && source ~/.venv/bin/activate && pip install conan
for c in clang cmake ninja python3 conan go docker curl; do printf '%-10s ' "$c"; command -v $c || echo MISSING; done
```

### 1.3 拿代码 & 目录速览

```bash
git clone <repo> gb_server && cd gb_server
# 已有代码（Linux 实测路径）：cd ~/workspace/gb_server
```

```
gb_server/
├── build.bat / build.sh               # 一键编译（依赖安装 + configure + build）
├── start_process.bat / start_process.sh   # 单进程启动脚本
├── conanfile.py                       # 依赖清单（yaml-cpp、glaze、Catch2…）
├── profiles/                          # Conan profile（编译器 / Debug|Release）
├── resource/config/                        # ★ .env（不入库）+ config.yml（入库）
├── resource/ssl/                           # 开发证书（不入库）
├── script/                            # Lua 业务脚本（common/ + server/<服务>/ + debug/，支持热重载）
├── cpp_services/                        # C++ 工程：common/ 框架源码 + server/ 4 个进程入口
├── go_services/                 # Go 服务（单 go.mod + 公共层 + 业务模块）
├── tests/                             # 五套件测试
├── tools/gen_deploy.py                # ★ 多实例部署生成器
├── tools/check_health.py              # ★ 运维巡检脚本
└── deploy/prometheus/                 # ★ 抓取配置 + 告警规则
```

---

## 2. 模块二：编译构建

### 2.1 依赖安装原理（先看懂，再执行）

`grpc/1.82.0` 与 `cpprestsdk/2.10.19` 在 VS2026 下编译不过，仓库在 `tools/conan/` 带了补丁配方。
Conan **本地缓存优先**，所以 `build.bat` 会先 `conan export` 两个补丁配方，再 `conan install`；
手工装依赖时必须照做，否则会拉 conancenter 原版配方而报错。

### 2.2 Windows 构建

```bat
:: 方式 A：一键（推荐）
build.bat                 :: 需要交互确认一次 "Continue to build? (Y/N)"
build.bat rebuild         :: 清 build/ 后全量重编

:: 方式 B：手工三步（在 x64 Native Tools Command Prompt 中）
conan export --name grpc --version 1.82.0 tools/conan/grpc
conan export --name cpprestsdk --version 2.10.19 tools/conan/cpprestsdk
conan install . -pr=profiles/msvc_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

### 2.3 Linux 构建

```bash
# 方式 A：一键（默认 venv = ~/.venv）
./build.sh                    # 交互确认一次
./build.sh rebuild            # 全量重编

# 方式 B：手工
python3 -m venv ~/.venv && source ~/.venv/bin/activate && pip install conan
conan install . -pr=profiles/clang_debug_pr --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug --parallel
```

> Release 把 profile 换成 `msvc_release_pr` / `clang_release_pr`，preset 换成 `conan-release`。

### 2.4 产物与常见坑

```
build/Debug/Debug/bin/
  db_server(.exe)  game_server(.exe)  scene_server(.exe)  gateway_server(.exe)  gb_tests(.exe)
```

| 坑 | 处理 |
|---|---|
| `CMakePresets.json` 找不到 | 必须先 `conan install`，preset 由它生成到 `build/<config>/generators/`，且**不要提交** |
| Windows `LNK1104: 无法打开 psapi.lib` | 漏了 MSVC 的 `INCLUDE`/`LIB`，用 `build.bat` 或 vcvarsall 环境 |
| 新增 `cpp_services/` 源文件不生效 | 全量 glob，需重新 `cmake --preset conan-debug` |
| `conan install` 报 profile 相关 | Linux 必须显式 `-pr=profiles/clang_debug_pr` |

### 2.5 Go 服务（可选）

```bash
cd go_services
go mod download          # 依赖：nats.go、yaml.v3、zap、lumberjack、prometheus client_golang、etcd clientv3
make build               # → bin/login-server(.exe)、mail-server(.exe)、chat-server(.exe)
go test ./... -count=1   # 公共层（含 logging/metrics/etcdclient）与业务模块单测
go vet ./...

# 改了 resource/proto/*.proto 后重新生成 Go 契约
cd resource/proto && ./proto_go.sh        # Windows: proto_go.bat
```

---

## 3. 模块三：测试验收

```bash
python tests/scripts/run_tests.py all            # 五套件，逐套件分进程
python tests/scripts/run_tests.py unit microbench
```

或直接用可执行文件：

```bash
BIN=build/Debug/Debug/bin/gb_tests        # Windows 加 .exe
$BIN "[unit]" --reporter compact
$BIN "[lua-unit]" --reporter compact
$BIN "[microbench]" --reporter compact
$BIN "[macrobench]" --reporter compact
export GB_TEST_PG_PASSWORD=... GB_TEST_REDIS_PASSWORD=...
$BIN "[lua-integration]" --reporter compact   # 需要外部中间件（第 4 章）
```

**基线**：`[unit]` 312 cases / 2033 assertions；`[lua-unit]` 7 文件 40 cases；
`[lua-integration]` 4 文件 32 cases；`[microbench]` 6 cases；`[macrobench]` 3 cases / 3075 assertions。
不带筛选参数时 `gb_tests` 会**按套件分进程**运行（各套件对 main worker / thread_local 的假设互斥）。

> 验收标准：五套件全部 `All tests passed`。任何失败先别往下走。

---

## 4. 模块四：中间件准备

`db_server` 需要 PG + Redis；`game_server` 不直连 Redis（片归属与玩家场景位置都经 NATS 走 db 代理；scene 的 KCP 地址读 etcd 服务发现）；跨语言通信需要 NATS；服务发现用 etcd。
`mongodb:` 为可选段（`host` 留空 = 不连接）：配置后各服务启动时会同步建池并 ping，用于活动/玩法/游戏存档等业务数据（`game` 通过 `mongo.*` 直连）。配置只含连接参数，**不写库名和集合名**——库名由业务代码定义（`mongo.Use("...")` / `mongo.Db("...")` 或 C++ `MongoManager` 的显式 `db` 参数），集合名是每次操作参数。相关键为可选的 `GB_MONGO_HOST / GB_MONGO_PORT / GB_MONGO_USER / GB_MONGO_PASSWORD / GB_MONGO_AUTH_SOURCE`，非回环地址必须配口令；认证库用 `GB_MONGO_AUTH_SOURCE`（如 `admin`），账号需对业务使用的各库有读写权限（或直接使用 `readWriteAnyDatabase` 角色）。
配置段见 `config.yml` 的 `pgsql:` / `redis:` / `mongodb:` / `nats:` / `etcd:`。

> **Redis 必须开启 AOF**：片归属 `<cluster>:slices` 是不带 TTL、不容丢的业务状态，只靠 RDB 快照会在宕机时丢归属；
> 玩家场景位置 `<cluster>:player_scene:<player_id>` 与花名册 `<cluster>:player_route:<player_id>` 带 7 天兜底 TTL，正常下线/离开会条件删除。
> 启动命令加 `--appendonly yes`（或 redis.conf 里 `appendonly yes`），建议 `appendfsync everysec`。

### 4.1 期望端口

| 组件 | 端口 | 容器名（实测环境） | `.env` 键 |
|---|---|---|---|
| PostgreSQL | 5432 | `postgres` | `GB_PG_HOST` / `GB_PG_PORT` / `GB_PG_USER` / `GB_PG_PASSWORD` / `GB_PG_DATABASE` / `GB_PG_POOL_SIZE`（schema 统一取 `GB_CLUSTER`） |
| 集群标识 | — | — | `GB_CLUSTER`（必填，如 `win_dev` / `linux_dev`，同时决定 NATS / etcd / Redis / Mongo / PG 的隔离前缀） |
| Redis | 6379 | `redis` | `GB_REDIS_HOST` / `GB_REDIS_PORT` / `GB_REDIS_PASSWORD` |
| MongoDB（可选） | 27017 | `mongodb` | `GB_MONGO_HOST` / `GB_MONGO_PORT` / `GB_MONGO_USER` / `GB_MONGO_PASSWORD` / `GB_MONGO_AUTH_SOURCE` |
| NATS | 4222（监控 8222） | `nats-server` | `GB_NATS_URL=nats://<host>:4222` |
| etcd | 2379 / 2380 | `etcd-server` | `GB_ETCD_URL=http://<host>:2379` |

### 4.2 启动 / 核对

```bash
cd ~/docker                # 已有编排目录（docker-compose.yml）
docker compose up -d postgres
docker ps --format '{{.Names}}\t{{.Status}}\t{{.Ports}}' | grep -E 'postgres|redis|etcd-server|nats-server'
```

若机器上还没有编排，最小启动示例（**口令请替换成自己的，别用示例值**）：

```bash
docker run -d --name redis -p 6379:6379 redis:7-alpine redis-server --requirepass '<REDIS_PWD>'
docker run -d --name nats-server -p 4222:4222 -p 8222:8222 nats:latest
docker run -d --name postgres -p 5432:5432 -e POSTGRES_USER=fys -e POSTGRES_PASSWORD='<PG_PWD>' -e POSTGRES_DB=postgres postgres:16-alpine
```

### 4.3 连通性自检（先于启动服务）

```bash
redis-cli -h <PG_OR_REDIS_HOST> -p 6379 -a '<REDIS_PWD>' ping          # PONG
PGPASSWORD='<PG_PWD>' psql -h <HOST> -U fys -d postgres -c 'select 1'   # 1
curl -s http://<HOST>:8222/varz | head -c 200                            # NATS 监控
curl -s http://<HOST>:2379/health                                        # etcd
```

> 若 Redis 不在 `127.0.0.1/localhost/::1`，**必须**配 `GB_REDIS_PASSWORD`，否则启动 fail-fast；
> PG 一律要求口令。断线后四种中间件都会自动重连（指数退避 / NATS 无限重试），无需重启进程。

### 4.4 多 database 与 SQL 迁移脚本

一个 PG 实例上按业务拆多个 database，每个库按**集群标识** `GB_CLUSTER` 分 schema 做环境隔离
（不再单独配置 `GB_PG_SCHEMA` / `pgsql.schema`）：`config.yml` 的 `cluster: "${GB_CLUSTER}"` 加载校验后，
同名校验 `GB_CLUSTER` 为合法标识（`^[a-z][a-z0-9_]{0,30}$` 且非 NATS 保留词），所有裸表名 SQL 落到 `cluster_` 对应 schema
（连接串带 `options=-csearch_path=<cluster>`，自动重连也带着）。
`GB_PG_DATABASE` 是**维护库**（通常 `postgres`），只用于启动时查 `pg_database` 和 `CREATE DATABASE`；
该用户需要有 `CREATEDB` 权限。
同一套 `GB_CLUSTER` 也决定其余四件中间件的顶层前缀：NATS subject `<cluster>.*` 与队列组 `<cluster>-<svc>-svc`、
etcd `/<cluster>/services|groups/...`、Redis `<cluster>:*`、MongoDB 库名 `<cluster>_<库名>`（如 `win_dev_game`）。
Windows 与 Linux 共用同一套中间件时各填各的集群名即可（如 `win_dev` / `linux_dev`），互不干扰。

库与表结构全部由 `resource/sql/` 目录决定，配置里不列库名：

```
resource/sql/
  user/   V001__init.sql                      # 目录名 = database 名
  game/   V001__init.sql
          V002__characters_player_index.sql  # 增量迁移示例
  order/  V001__init.sql
```

- 启动 db_server 时：查 `pg_database`，库不存在才 `CREATE DATABASE`（存在就跳过）→ 每库一个连接组
  → 先连组内主连接 → `CREATE SCHEMA IF NOT EXISTS <cluster>` → 按 `<cluster>.schema_migrations` 顺序执行未跑过的
  `V<序号>__<描述>.sql`，成功后记版本。单个文件一次发送，PG 隐式事务，失败即停并记 ERROR 日志。
- **加库**：在 `resource/sql/` 下加同名目录和 `V001__init.sql`；**改表结构**：加 `V002__*.sql`。
  两者都只需改 SQL 文件，config.yml / .env / C++ 代码零改动，重启即生效。
- 版本号必须从 1 连续、不可重复；目录名须匹配 `^[a-z_][a-z0-9_]*$`（<=63 字符），
  且 `GB_CLUSTER` 作为 schema 名须匹配 `^[a-z][a-z0-9_]{0,30}$`，校验不通过直接启动失败。
  已执行版本不会重跑，改过的历史文件不再生效。
- `tools/quick_start.py` 生成目录会把 `pgsql.sql_dir` 指回仓库 `resource/sql`（与 `lua.dir` 同一套做法），
  改 SQL 文件立即生效，不用同步到生成目录。
- `GB_PG_POOL_SIZE`（`pgsql.pool_size`，默认 1，范围 1..32）决定每个 database 的连接数：
  1 = 单连接旧行为；调大后业务 SQL 在组内 round-robin 分发，某条断开会自动跳过其余连接。
  启动期 DDL / migration 只在主连接上串行执行，因此不会重复跑版本脚本；连接串都带同一个
  `search_path=<cluster>`，环境隔离不随连接数变化。需要跨语句事务时用 `Acquire()` 持有单条连接。

---

## 5. 模块五：配置体系（最容易出错的一章）

### 5.1 两个文件与优先级

| 文件 | 职责 | 入库 |
|---|---|---|
| `resource/config/.env` | 敏感信息：口令、IP、token、URL | ❌（`.gitignore` 忽略，只有 `.env.example` 入库） |
| `resource/config/config.yml` | 结构：端口表、实例表、中间件段、日志、会话、Lua | ✅ |

```
进程环境变量 > 实例 .env > config.yml 的 ${KEY} 展开 > 代码默认值
```

- `${KEY}` 支持递归展开（最多 8 层），**缺 key 立即 fail-fast**，错误信息含 yml 路径 + key 名。
- `file:PATH` 可作 Docker secrets 通道；历史 `env:VAR` 等价 `${VAR}`。
- `GB_CONFIG_FILE` / `GB_ENV_FILE` 是**定位键**，必须先从进程 env 读到才能找到 `.env`；
  C++ 的 `-e` / `-i` 命令行参数属显式覆盖，优先级最高。
- C++ 与 Go **共用同一份配置**。

### 5.2 首次生成 `.env`

```bash
cp resource/config/.env.example resource/config/.env
# 或由脚本生成/补全（推荐；可重复执行，只补缺失键，不覆盖已有值）
tools/init_env.sh --host-ip 192.168.31.186
# .env 在远端主机时直接走 ssh 读回补全并写回（远端缺新键也可这样补齐）
python tools/init_env.py --env 192.168.31.186:~/workspace/gb_server/resource/config/.env
```

`quick_start.py` / `server_panel.py` / `gen_deploy.py` 的 `-e` / `--env` 同样支持远端地址：
`[user@]host:/abs/path`、`[user@]host:~/path` 或 `ssh://[user@]host[:port]/abs/path`，
沿用 `~/.ssh/config` 与系统 `ssh`（交互输密码或密钥/agent 免密），详见
[tools/README.md](../tools/README.md)。

按机器实际填（下面是结构示例，值请替换）：

```ini
# 集群标识（必填）：Windows / Linux 共用中间件时各用各的集群名，隔离五件套顶层前缀
# 规则 ^[a-z][a-z0-9_]{0,30}$，不得为 NATS 保留词 broadcast/group/all
GB_CLUSTER=win_dev

# 服务监听 IP（已取消 win/linux 区分）
GB_BIND_IP=0.0.0.0
# 对外宣告 IP：其他服务互连、etcd 注册、下发给客户端的 gate 地址，必须是本机真实可达 IP
GB_ADVERTISE_IP=192.168.31.124

# admin 管理面 Bearer token，至少 16 字符；Prometheus 也用这个
GB_ADMIN_TOKEN=<至少16字符的随机串>

# PostgreSQL
GB_PG_HOST=192.168.31.186
GB_PG_PORT=5432
GB_PG_USER=fys
GB_PG_PASSWORD=<PG 口令>
GB_PG_DATABASE=postgres
GB_PG_POOL_SIZE=1

# Redis
GB_REDIS_HOST=192.168.31.186
GB_REDIS_PORT=6379
GB_REDIS_PASSWORD=<Redis 口令>

# 中间件 URL
GB_NATS_URL=nats://192.168.31.186:4222
GB_ETCD_URL=http://192.168.31.186:2379

# 单实例保持 0；多实例由生成器写进各自的 .env
GB_INSTANCE_ID=0
```

生成 token 的办法：

```bash
# LINUX
openssl rand -hex 24
# WIN (PowerShell)
# -join ((1..48) | ForEach-Object { '{0:x}' -f (Get-Random -Max 16) })
```

也可用进程 env 覆盖（**优先级高于 `.env`**，适合容器/CI，不必落地文件）：

```bash
export GB_ADMIN_TOKEN=override-token-20261225-abcdef
```

### 5.3 `config.yml` 逐段说明

```yaml
bind_ip: "${GB_BIND_IP}"                 # 监听地址，可为 0.0.0.0（不再区分 win/linux IP）
advertise_ip: "${GB_ADVERTISE_IP}"       # 对外宣告地址：互连 / etcd 注册 / 下发 gate，不可通配

port_stride: 100                         # 每类服务预留 100 个端口
port_bases:                              # 按端点类别分带
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000

service_types:                           # 键 = 连续 APP_TYPE 枚举值；kinds = 该类监听的端点
  1: { name: db,      kind: cpp, kinds: [tcp, http, admin] }
  2: { name: game,    kind: cpp, kinds: [tcp, admin] }
  3: { name: scene,   kind: cpp, kinds: [tcp, admin] }
  4: { name: gateway, kind: cpp, kinds: [tcp, admin] }
  5: { name: login,   kind: go,  kinds: [go_http] }
  6: { name: mail,    kind: go,  kinds: [go_http] }
  7: { name: chat,    kind: go,  kinds: [go_http] }

instances:                               # 每类服务要启动的实例号（从 1 起）
  db: [1]   game: [1]   scene: [1]   gateway: [1]   login: [1]   mail: [1]   chat: [1]

admin:   { token: "${GB_ADMIN_TOKEN}" }   # 管理面 Bearer
pgsql:   { host: "${GB_PG_HOST}", port: "${GB_PG_PORT}", ..., password: "${GB_PG_PASSWORD}" }
redis:   { host: "${GB_REDIS_HOST}", password: "${GB_REDIS_PASSWORD}", pool_size: 2, ... }
nats:    { url: "${GB_NATS_URL}", connect_timeout_ms: 5000, ... }
etcd:    { url: "${GB_ETCD_URL}" }
session: { ttl_sec: 86400 }              # 会话 token 有效期

log:                                     # 日志（第 7.3 节）
  level: info
  dir: logs
  console: true
  async: true
  max_size_mb: 100
  max_files: 10

lua:                                     # 沙箱 / 热重载（第 7.9 节）
  watch: false
  debug: false
  watch_interval_ms: 500
  debounce_ms: 400
  dir: ../script
  entry: ""                              # 入口（相对 dir）；留空按服务推导 server/<service>/main.lua
```

> **没有 `groups:` 段**：哪些 game / gateway 属于哪组、组权重多少都不写在配置里。组号由进程启动参数 `-g <组号>` 指定
> （game / gateway 才生效，默认 1），机器权重 `-w <权重>` 只对 game 生效（默认 1，写入 etcd 注册 JSON 的 `weight`）；
> db 从 etcd 里的在线 game 实时汇总每组权重（同组 game 的 `-w` 之和）并重建选组环，新开组不用改配置、不用重启已有进程。

### 5.4 端口公式（必背）

```
port = port_bases[kind] + app_type * port_stride + (instance_id - 1)
```

- `app_type` 即连续 `APP_TYPE` 枚举值（1..64；当前 1=db、2=game、3=scene、4=gateway、5=login、6=mail、7=chat），**直接作为端口分块槽位**，`0=APP_None` 非法
- `kind`：`tcp / http / admin / go_http`，各类基准见 `port_bases`
- `instance_id` **从 1 起（1..100）**，每一类服务独立编号，`port_stride=100` 保证按类型自动分块、互不冲突；
  加载器仍展开全部 `(app_type, kind, id)` 并校验**端口全局唯一**、`app_type` 合法、`instances` 服务名已登记；冲突直接启动失败。

| 进程 | APP_TYPE | 业务 TCP | 业务 HTTP | admin（id=1，监听 GB_BIND_IP） |
|---|---|---|---|---|
| db_server | 1 (`APP_DB`) | 11100 | 20100 | 30100 |
| game_server | 2 (`APP_GAME`) | 11200 | — | 30200 |
| scene_server | 3 (`APP_SCENE`) | 11300 | — | 30300 |
| gateway_server | 4 (`APP_GATEWAY`) | 11400 | — | 30400 |
| login-server（Go） | 5 (`APP_LOGIN`) | — | 18500 (`go_http`) | — |
| mail-server（Go） | 6 (`APP_MAIL`) | — | 18600 (`go_http`) | — |
| chat-server（Go） | 7 (`APP_CHAT`) | — | 18700 (`go_http`) | — |

> 登录入口是 `POST http://<host>:18500/api/login`（Go `login-server`）。它校验完请求参数后走 NATS：
> db 校验账号密码并用一致性 hash 选组，选中的 game 记录玩家、选同组 gateway，响应里的
> `data.gateway` 是客户端要连的网关 TCP 地址，`data.token` 是会话 token。

同类多实例依次 +1（如 `gateway1..3` 的 admin 为 `30400 / 30401 / 30402`，`scene1..3` 为 `30300 / 30301 / 30302`），
每类都从 1 开始，无需手工避让其它服务类型。

### 5.5 fail-fast 报错速查

| 报错 / 现象 | 原因 |
|---|---|
| `引用了未定义的键 ${KEY}` | `.env` 缺 key 且进程环境没有；报错里带 yml 路径 |
| admin token 相关失败 | `GB_ADMIN_TOKEN` 为空或 < 16 字符 |
| PG / Redis 口令校验失败 | PG 必填口令；Redis 非回环地址必填口令 |
| 端口冲突 / 未知 app_type / 端点类别缺基准 | `service_types` / `port_bases` / `instances` 段写错 |
| `GB_INSTANCE_ID 非法: "0"（应为 1..100）` | 旧版共用 `.env` 残留了 `GB_INSTANCE_ID=0`；改为 `1` 或删掉该键（实例专属，应由 `-i` 或实例 `.env` 提供） |
| 日志/Lua 配置非法 | 非法级别、布尔、大小、路径穿越 |

改 `config.yml` / `.env` **需要重启进程**；只有 Lua 脚本支持热重载。

### 5.6 开发证书（可选）

```bash
tools/gen_dev_certs.sh        # Windows: tools\gen_dev_certs.bat
```

生成物在 `resource/ssl/`，`*.key/.crt/.csr/.srl/.pem` 已被 `.gitignore` 忽略；
**生产证书由部署系统注入**，不要用开发脚本生成生产凭据。

---

## 6. 模块六：首次启动（单进程）

### 6.1 命令行参数

```
-t / --type <APP_TYPE>       必需，十进制连续枚举：1=db / 2=game / 3=scene / 4=gateway / 5=login / 6=mail / 7=chat
-r / --res <资源根目录>      指向 resource/，程序读 <resource>/config/config.yml 与 <resource>/config/.env
-i / --instance <1..100>     实例号（每类服务从 1 起），端口 = port_bases[kind] + app_type * stride + (该值 - 1)
-e / --env <实例 .env 路径>  实例专属配置，覆盖默认 <resource>/config/.env
-g / --group <1..100>        组号，默认 1；仅 game / gateway 生效（写入 etcd 组键 /<cluster>/groups/<组>/<服务>/<实例>）
-w / --weight <1..100>       机器权重，默认 1；仅 game 生效（同组在线 game 的 -w 汇总为组权重）
```

### 6.2 用脚本启动（最省事）

```bat
:: WIN
start_process.bat -s db      -t Debug
start_process.bat -s game    -t Debug
start_process.bat -s scene   -t Debug
start_process.bat -s gateway -t Debug
start_process.bat -s login   -t Debug
start_process.bat -s mail    -t Debug
start_process.bat -s chat    -t Debug
```

```bash
# LINUX
sh start_process.sh -s login -t Debug
# 其他服务：-s db / -s game / -s scene / -s gateway / -s mail / -s chat；可加 -i <实例号>（默认 1）、-e <.env 路径>（默认 resource/config/.env）、-g <组号>（默认 1）、-w <权重>（默认 1）
```

脚本会：按自身所在目录定位项目根 → 由 `-s` 预设解析 exe 与 `APP_TYPE` → 拼出 `build/<type>/<type>/bin/<exe>`（Go 服务为 `go_services/bin/`）→
检查 exe 与 `.env` 存在 → 打印本服务 Lua 入口（若有）→ 带 `-t <APP_TYPE> -i <实例号> -r <resource> -e <.env>` 启动；
game / gateway 额外带 `-g <组号>`，game 还带 `-w <权重>`（不传分别默认 1）。
`-n <exe>` 可直接指定可执行文件（配合 `-a <APP_TYPE>`）。`-s` 预设与 `APP_TYPE`：

| 预设 | 可执行文件 | APP_TYPE | Lua 入口（`lua.entry` 留空时） |
|---|---|---|---|
| `-s db` | `db_server` | 1 | `server/db/main.lua` |
| `-s game` | `game_server` | 2 | `server/game/main.lua` |
| `-s scene` | `scene_server` | 3 | `server/scene/main.lua` |
| `-s gateway` | `gateway_server` | 4 | `server/gateway/main.lua` |
| `-s login` | `go_services/bin/login-server` | 5 | —（Go 服务不加载 Lua） |
| `-s mail` | `go_services/bin/mail-server` | 6 | —（Go 服务不加载 Lua） |
| `-s chat` | `go_services/bin/chat-server` | 7 | —（Go 服务不加载 Lua） |

> 多实例部署（每类实例号、各实例独立 `.env`）用第 9 章的 `tools/gen_deploy.py` 生成的 `start_all.*` / `stop_all.*`。

### 6.3 直接命令行（排障推荐）

```bash
# LINUX（在仓库根）
build/Debug/Debug/bin/gateway_server -t 4 -r "$PWD/resource"
go_services/bin/login-server -t 5 -r "$PWD/resource"

# WIN
build\Debug\Debug\bin\gateway_server.exe -t 4 -r "%CD%\resource"
go_services\bin\login-server.exe -t 5 -r "%CD%\resource"
```

### 6.4 预期结果

```bash
curl -s http://127.0.0.1:30400/healthz     # {"status":"ok"}（gateway 实例 1）
curl -s http://127.0.0.1:30400/readyz      # {"status":"ready",...,"checks":[{"name":"server","ok":true,...}]}
```

- 启动失败：`App::Init() != 0` → 打印原因 → 退出码 `1`（不会崩溃、不会 139）。
- 日志统一写在项目根 `logs/<服务名>/<服务名><实例号>_<YYYYMMDD_HHMMSS>.log`（如 `logs/game/game2_20261226_173000.log`），按大小轮转；C++（含 Lua 脚本）用 spdlog、Go 服务用 zap + lumberjack，规则完全一致。运行时可用 `POST /admin/log/level` 改级别。

---

## 7. 模块七：运维检测怎么配置（重点）

运维检测分四层，**从内到外**依次配置：

```
① 进程内 admin 端点（探针 + 鉴权）  ← 代码内置，只需配 token/端口
② 日志与 trace_id                  ← config.yml 的 log: 段
③ /metrics 指标                    ← 代码内置，Prometheus 来抓
④ Prometheus + 告警 + 巡检脚本      ← deploy/prometheus/ 与 tools/check_health.py
   （可选）Grafana 看板             ← deploy/grafana/（预置数据源 + 运行总览看板）
```

### 7.1 第一层：admin 管理面

每个进程独立监听 `<bind_ip>:<port_bases.admin + app_type * port_stride + (实例号 - 1)>`（默认 bind_ip=0.0.0.0），
（实例号从 1 起，见 [5.4 端口公式](#54-端口公式必背)），
token 由 `admin.token: "${GB_ADMIN_TOKEN}"` 注入。**不要暴露到公网**，外部访问走 SSH 隧道 / 反代。

| 方法与路径 | 鉴权 | 说明 |
|---|---|---|
| `GET /healthz` | 免 | 进程存活 `{"status":"ok"}` |
| `GET /livez` | 免 | 存活探针（同上） |
| `GET /readyz` | 免 | 逐项就绪，未就绪 `503` + `{"checks":[...]}` |
| `GET /metrics` | Bearer | Prometheus 文本，带 `# HELP` / `# TYPE` |
| `GET /version` | Bearer | `{"app","app_type","version","build_time"}` |
| `POST /admin/log/level` | Bearer | 运行时改日志级别 `{"level":"debug"}` 或 `?level=debug` |
| `POST /admin/lua/reload` | Bearer | Lua 热重载 `{"dry_run":true}` / `{"workers":[0]}` / `{}` |
| `POST /admin/lua/rollback` | Bearer | 回滚到 last-good |
| `GET /admin/lua/status` | Bearer | 当前/上次版本、watch、最近结果 |

鉴权头：`Authorization: Bearer <GB_ADMIN_TOKEN>`（常量时间比较，失败 `401` + `WWW-Authenticate: Bearer`）。
审计日志形如 `[Admin] op=<op> remote=<ip> result=ok|fail|bad_request`。

```bash
TOKEN=$(grep -E '^GB_ADMIN_TOKEN=' resource/config/.env | cut -d= -f2)
curl -s http://127.0.0.1:30400/healthz
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:30400/version
curl -s -X POST -H "Authorization: Bearer $TOKEN" \
     -H 'Content-Type: application/json' -d '{"level":"debug"}' \
     http://127.0.0.1:30400/admin/log/level
```

### 7.2 探针怎么给编排用

| 探针 | 给谁用 | 期望 |
|---|---|---|
| `/livez` | 容器 liveness / systemd 看门狗 | HTTP 200 |
| `/readyz` | 容器 readiness / 负载均衡摘挂 | HTTP 200；503 时响应体列出未就绪项 |
| `/healthz` | 人工巡检 / 脚本 | HTTP 200 |

`/readyz` 是**逐项检查**（如 `checks:[{"name":"server","ok":true,"detail":"..."}]`），
503 时先看响应体再翻启动日志里的 `[Server]` / admin 日志。

### 7.3 第二层：日志与 trace_id

```yaml
log:
  level: info            # trace/debug/info/warn/error/critical/off
  dir: logs              # 项目根下；C++ 与 Go 共用同一套落盘规则
  console: true
  async: true
  max_size_mb: 100       # 单文件轮转大小
  max_files: 10          # 保留份数
```

- 一次启动写一个文件：`<dir>/<service>/<service><instance>_<YYYYMMDD_HHMMSS>.log`，
  按大小轮转（`max_size_mb` / `max_files`）。`GB_LOG_ROOT` 可以改日志根目录，
  `GB_LOG_STAMP` 用来指定文件名里的时间戳；`quick_start.py` 启动时会同时传这两个变量，
  这一批服务的文件名时间戳就是同一个。
- 每条日志都带 `文件名:行号`（`%s:%#`），Lua 脚本日志也一样。
- 非法级别 / 布尔 / 大小 / 路径穿越会在 `ServerApp::OnInit` fail-fast。
- 运行时改级别：`POST /admin/log/level`（不用重启）。
- **trace_id**：HTTP 入口读 `X-Trace-Id`（合法 16..32 位 hex 沿用并回写响应头，非法重新生成），
  HTTP Client 自动附带，NATS 发布写消息头，Redis/PG 异步回调 `WrapCallback` 还原上下文；
  `LOG_*` 宏在有上下文时加 `tid=<id>| ` 前缀。跨服务排障按 tid 检索日志：

```bash
grep 'tid=' logs/*/*.log | head
curl -s -H 'X-Trace-Id: AABBCCDDEEFF00112233445566778899' http://127.0.0.1:20100/api/... -i | grep -i x-trace
```

### 7.4 第三层：metrics 指标

```bash
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:30400/metrics | grep -E '^# (HELP|TYPE) gb_|^gb_'
```

指标分组（全部带 `# HELP`）：

| 分类 | 代表指标 |
|---|---|
| 内置 | `gb_uptime_seconds`、`gb_build_info{app,version}` |
| 认证 | `gb_auth_login_success_total`、`gb_auth_login_failed_total`、`gb_auth_rate_limited_total` |
| 连接/消息 | `gb_connections_total/current`、`gb_messages_received_total`、`gb_messages_bytes_sent_total`、`gb_messages_dropped_total{reason}` |
| RPC | `gb_rpc_calls_total`、`gb_rpc_duration_seconds`（直方图 1ms..10s） |
| Worker/背压 | `gb_worker_queue_depth{worker}`、`gb_worker_overloaded{worker}`、`gb_backpressure_paused_sessions` |
| 中间件 | `gb_redis_connected`、`gb_pg_reconnect_attempts_total`、`gb_mongo_connected`、`gb_mongo_ops_total`、`gb_mongo_op_errors_total`、`gb_nats_messages_dropped_total`、`gb_etcd_connected` |
| Lua | `gb_lua_reload_total{result}`、`gb_lua_version_info{worker,version}` |

> **指标按首次使用出现**：刚启动没流量时很多 `gb_*` 看不到是正常的，需要连接 / 收发 / RPC / 重连事件触发。

### 7.5 第四层：Prometheus 接入（逐步照做）

**Step 1 — 写 token 文件**（值必须与进程 `GB_ADMIN_TOKEN` 完全一致，单行、无引号、无 `\r\n`）：

```bash
sudo mkdir -p /etc/prometheus/secrets
printf '%s' "$TOKEN" | sudo tee /etc/prometheus/secrets/admin_token >/dev/null
sudo chmod 644 /etc/prometheus/secrets/admin_token   # 运行 Prometheus 的用户（容器内是 nobody）必须可读
```

也可以放到仓库内 `deploy/prometheus/secrets/admin_token`（已被 `.gitignore` 忽略）。

**Step 2 — 核对 `deploy/prometheus/prometheus.yml`**：

```yaml
global:
  scrape_interval: 15s
  scrape_timeout: 5s
  evaluation_interval: 15s
  external_labels: { cluster: gb_server }

rule_files:
  - /etc/prometheus/alert_rules.yml          # 容器内绝对路径

scrape_configs:
  - job_name: gb_server
    metrics_path: /metrics
    bearer_token_file: /etc/prometheus/secrets/admin_token
    static_configs:
      - targets: ['127.0.0.1:30100']
        labels: { app: db }
      - targets: ['127.0.0.1:30200']
        labels: { app: game }
      - targets: ['127.0.0.1:30300']
        labels: { app: scene }
      - targets: ['127.0.0.1:30400']
        labels: { app: gateway }

  - job_name: gb_go                        # Go 服务直接在 go_http 端口暴露 /metrics（无 admin 端口）
    metrics_path: /metrics
    bearer_token_file: /etc/prometheus/secrets/admin_token
    static_configs:
      - targets: ['127.0.0.1:18500']
        labels: { app: login }
      - targets: ['127.0.0.1:18600']
        labels: { app: mail }
      - targets: ['127.0.0.1:18700']
        labels: { app: chat }
```

> 宿主机直接跑 Prometheus 时，把 `bearer_token_file` 与 `rule_files` 改成**实际绝对路径**
> （例如 `/home/fys/workspace/gb_server/deploy/prometheus/secrets/admin_token`）。
> admin 监听 `GB_BIND_IP`（默认 `0.0.0.0`，包含回环），宿主机直接跑 Prometheus 时仍可通过 `127.0.0.1` 抓取；如需其他抓取地址，改 `targets`。

**Step 3 — 校验配置**：

```bash
promtool check config deploy/prometheus/prometheus.yml
promtool check rules deploy/prometheus/alert_rules.yml
```

**Step 4 — 启动 Prometheus**（Linux 用 host 网络才能访问回环地址）：

```bash
cd <repo>/deploy/prometheus
docker run -d --name gb-prometheus --network host \
  -v $PWD/prometheus.yml:/etc/prometheus/prometheus.yml:ro \
  -v $PWD/alert_rules.yml:/etc/prometheus/alert_rules.yml:ro \
  -v /etc/prometheus/secrets/admin_token:/etc/prometheus/secrets/admin_token:ro \
  -v gb-prometheus-data:/prometheus \
  prom/prometheus:v2.53.0 \
  --config.file=/etc/prometheus/prometheus.yml --storage.tsdb.path=/prometheus
```

**Step 5 — 验收**：

```bash
curl -s http://127.0.0.1:9091/api/v1/targets | head -c 500   # 全部 target 均 "health":"up"（当前配置 10 个：7 C++ + 3 Go）
# 或浏览器打开 http://127.0.0.1:9091/targets，查询 up{job="gb_server"}
```

| target 状态 | 原因 |
|---|---|
| DOWN + 401 | `admin_token` 文件与进程 token 不一致（注意末尾换行） |
| DOWN + `permission denied` | token 文件是 600 且属主不是容器用户（Prometheus 容器以 nobody 运行），`chmod 644` 后重启 prometheus |
| DOWN + connection refused | 进程没起 / 端口没监听 / 容器没用 `--network host` |
| UP 但没 `gb_*` | 无流量，指标按需出现 |

### 7.6 告警规则（`alert_rules.yml`）

| 告警 | 条件 | 级别 |
|---|---|---|
| `GbServerTargetDown` | `up{job="gb_server"} == 0` 持续 1m | critical |
| `GbServerLoginFailedBurst` | `increase(gb_auth_login_failed_total[5m]) > 100` 持续 2m | warning |
| `GbServerRateLimitBurst` | `increase(gb_auth_rate_limited_total[5m]) > 20` 持续 1m | warning |
| `GbGoTargetDown` | `up{job="gb_go"} == 0` 持续 1m | critical |
| `GbGoHttp5xxBurst` | `increase(gb_go_http_requests_total{code=~"5.."}[5m]) > 20` | warning |
| `GbGoNatsDisconnected` | `gb_go_nats_connected == 0` | warning |
| `GbGoEtcdConnectFailures` | `increase(gb_go_etcd_connect_failures_total[5m]) > 5` | warning |

上表是主要告警示例；完整规则共 20 条，见 `deploy/prometheus/alert_rules.yml`。C++ 侧另有
`GbServerNatsDisconnected` / `GbServerRedisDisconnected` / `GbServerPgDisconnected`（critical）、
`GbServerWorkerOverloaded`（critical）、`GbServerReconnectStorm`、`GbServerBackpressurePaused`、
`GbServerMessageDroppedBurst`、`GbServerRpcTimeoutRate`、`GbServerSendFailureBurst`、
`GbServerLuaReloadFailed` 等，覆盖依赖断连、过载背压、消息丢弃与 RPC 错误率。

通知需自行接 **Alertmanager**（项目不带）；主机资源指标建议另配 `node_exporter`。
多实例时端口变多，记得同步扩展 `prometheus.yml` 的 `static_configs.targets` 并给 `app` 标签加实例区分。
仓库自带的 `deploy/prometheus/prometheus.yml` 已经列了 game/gateway/scene 的 1、2 号实例（30200/30201、30400/30401、30300/30301）与 db1（30100），带 `instance_name` 标签，共 7 个 C++ + 3 个 Go = 10 个 target。只跑单实例时删掉对应 2 号实例的 target 即可。完整上线/验收/排障步骤见 [监控栈上线操作清单](../deploy/MONITORING_CHECKLIST.md)。

> 想直接看图：下一节 7.6.1 用仓库自带的 `deploy/grafana/` 把 Grafana 看板接上
> （Linux 下与 Prometheus 一起用一条 compose 命令启动）。

### 7.6.1 Grafana 看板接入（可选，预置资源开箱即用）

`deploy/grafana/` 已备好预置数据源与看板，**Grafana 不需要 `GB_ADMIN_TOKEN`**（token 只由 Prometheus 抓 `/metrics` 时携带）；
抓取序列都带 target 标签 `app`（C++：`db/game/scene/gateway`；Go：`login/mail/chat`），`gb_server_overview.json` 与 `gb_go_services.json` 两个看板顶部均用模板变量 `app` 过滤。

```bash
# 1) token 文件（也可继续用 /etc/prometheus/secrets/admin_token，compose 挂载的是仓库内路径）
mkdir -p deploy/prometheus/secrets
printf '%s' "$GB_ADMIN_TOKEN" > deploy/prometheus/secrets/admin_token
chmod 644 deploy/prometheus/secrets/admin_token   # 容器内 Prometheus 以 nobody 运行，600 会 permission denied

# 2) 可选：Grafana 管理员密码（不设默认 admin，仅限本地/内网）
export GB_GRAFANA_PASSWORD='换成你的强口令'

# 3) 一键起 Prometheus + Grafana（Linux host 网络；如已按 7.5 Step 4 起过 gb-prometheus 先 docker rm -f gb-prometheus）
#    默认 Grafana 端口 3300；要换端口用 GB_GRAFANA_PORT=3001 docker compose ... up -d 重建容器
docker compose -f deploy/grafana/docker-compose.yml up -d
```

打开 `http://127.0.0.1:3300`（或 `GB_GRAFANA_PORT` 指定的端口；`admin` / `GB_GRAFANA_PASSWORD`，未设则 `admin`）→
**Dashboards → gb_server → gb_server 运行总览**：

| 看板行 | 内容 |
|---|---|
| 概览 | 存活 `up`、运行时长、当前连接数、构建版本 |
| 连接与消息 | 消息收发/丢弃速率、新建连接速率、当前连接数 |
| Worker 与背压 | 队列深度、过载（0/1）、待处理 RPC、背压暂停会话 |
| RPC | 完成/失败/超时/取消速率、耗时 P50/P95/P99 |
| 认证与登录风控 | 登录成功/失败/限流速率；5 分钟增量对照告警阈值（100 / 20） |
| 中间件连接 | redis/pg/nats/etcd 连接状态、重连与失败速率、NATS 发布/丢弃 |
| Lua 热重载 | 1 小时重载次数（ok/fail）、各 Worker 生效版本 |

- 验证：`curl -s http://127.0.0.1:3300/api/health` 返回 `"database":"ok"`；先确认 7.5 Step 5 的 targets 全部 UP（单实例 7 个，按 LAYOUT 全量启动时 10 个：7 个 C++ + 3 个 Go）。
- **No data 属正常**：指标按首次使用出现（要有连接/消息/RPC/认证等事件），把时间范围拉到 1h 或先制造流量。
- 面板查询用 `$__rate_interval`（Grafana 按 15s 抓取间隔自动取 ≥4 个采样点），告警规则仍用固定 `[5m]`。
- **Docker Desktop（Windows/macOS）不支持 host 网络**：按 `deploy/prometheus/README.md` 7.2 节方式 B
  （端口映射 + `host.docker.internal`，Prometheus targets 与 Grafana 数据源 URL 都要改）；
- 已有 Grafana / 不想用 compose：挂载 `deploy/grafana/provisioning` 与 `dashboards` 即可（免手工建数据源与导入，
  数据源 uid 固定 `gb-prometheus`）；手工在界面建数据源再导看板时，若 uid 不一致需替换看板 JSON 中的 uid。
- 告警仍需 Alertmanager（Prometheus 规则）或在 Grafana Alerting 里另建规则，二选一避免重复通知；完整步骤与排障见
  [Prometheus 说明第 7 节](../deploy/prometheus/README.md#7-grafana-看板接入)、[Grafana 资源说明](../deploy/grafana/README.md)。

### 7.7 可选：探测 `/readyz`

`prometheus.yml` 末尾有注释掉的 `gb_server_ready` job（blackbox_exporter + `http_2xx` 模块），
放开后把 `/readyz` 纳入探测；该路径免鉴权。

### 7.8 第四层补充：一键巡检脚本 `tools/check_health.py`

对每个 admin 端口依次检查 `/healthz`、`/livez`、`/readyz`、`/metrics`（带 token 且含
`gb_uptime_seconds`）、`/version`（带 token）。token 自动从 `--token` / `--token-file` /
`GB_ADMIN_TOKEN` / `deploy/prometheus/secrets/admin_token` / `resource/config/.env` 里找。

默认端口**按 `resource/config/config.yml` 动态展开**：读 `port_bases.admin` / `port_stride` /
`service_types` / `instances`，按端口公式算出全部实例的 admin 端口（多实例自动覆盖），
并用 `login1`、`gateway2` 之类标注实例名；解析不到配置才回退到单实例内置值。

```bash
python tools/check_health.py                                   # 默认 = config.yml 全部实例的 admin 端口
python tools/check_health.py --ports 30400,30300,30200
python tools/check_health.py --token-file deploy/prometheus/secrets/admin_token --json
```

期望输出：

```
=== gb_server 巡检  host=127.0.0.1  token=resource/config/.env:GB_ADMIN_TOKEN ===
  :30400  gateway  healthz=OK  livez=OK  readyz=OK  metrics=OK  version=OK
  :30300  scene    healthz=OK  livez=OK  readyz=OK  metrics=OK  version=OK
  :30200  game     healthz=OK  livez=OK  readyz=OK  metrics=OK  version=OK
  :30100  db       healthz=OK  livez=OK  readyz=OK  metrics=OK  version=OK
  ...
=== 结果: 全部通过 ===
```

退出码 `0` 全通过、`1` 有 FAIL、`2` 参数错误；`--json` 便于 CI 解析。
放进定时巡检：

```bash
# crontab：每 5 分钟巡检，失败写日志
*/5 * * * * cd /path/to/gb_server && python tools/check_health.py >> /var/log/gb_health.log 2>&1
```

Windows 计划任务用 `python tools\check_health.py --ports ...` 即可（脚本跨平台，仅标准库）。

### 7.9 运行时运维动作（不重启进程）

| 动作 | 命令 |
|---|---|
| 改日志级别 | `POST /admin/log/level` |
| Lua 预检 | `POST /admin/lua/reload {"dry_run":true}` |
| Lua 灰度/全量 | `{"workers":[0]}` → `{}` |
| Lua 回滚/状态 | `POST /admin/lua/rollback {}` / `GET /admin/lua/status` |

> `lua.watch: false` 时**改源文件不会自动生效**，必须下发 GM 命令；`watch: true`（Debug 默认）
> 保存约 1 秒自动生效。每个进程 admin 端口不同，需逐进程下发。
> 每个服务入口由 `lua.entry`（留空按服务名推导 `server/<service>/main.lua`）决定，启动日志
> `[Lua] initialized ... entry=server/<服务>/main.lua` 可用于核对。

### 7.10 运维检测配置清单

- [ ] `GB_ADMIN_TOKEN` ≥ 16 字符，且 `.env` / 进程 env / `admin_token` 文件三处一致
- [ ] 4 个 admin 端口按 `GB_BIND_IP` 绑定（默认 `0.0.0.0`）
- [ ] `/healthz` `/livez` `/readyz` 返回 200
- [ ] `/metrics` 带 token 返回 200 且含 `gb_uptime_seconds`
- [ ] `promtool check config/rules` 通过
- [ ] `/targets` 4 个 UP
- [ ] Alertmanager / node_exporter 按需接入
- [ ] Grafana 看板（可选）：`deploy/grafana/docker-compose.yml` 起栈或挂载其 provisioning，数据源 `gb-prometheus` 测试通过、《gb_server 运行总览》有数据（7.6.1）
- [ ] `check_health.py` 全通过，并接入 cron / CI
- [ ] `logs/<服务名>/` 可写、文件名含服务名+编号+时间戳、轮转生效、trace_id 前缀正常

---

## 8. 模块八：多实例部署生成

### 8.1 `tools/gen_deploy.py` 参数

| 参数 | 说明 |
|---|---|
| `--db N` / `--game N` / `--scene N` / `--gateway N` / `--login N` / `--mail N` / `--chat N` | 各类实例数（不给参数默认 `--login 3`） |
| `--service NAME:N` | 通用写法，可重复 |
| `--out DIR` | 输出目录，默认 `deploy/` |
| `--config` / `--env` | 源 `config.yml` / `.env`（默认 `resource/config/` 下） |
| `--bin-dir DIR` | **C++** 已编译 exe 目录（默认 `build/Debug/Debug/bin`） |
| `--go-bin-dir DIR` | **Go** 已编译 exe 目录；不指定时依次查 `--bin-dir` 与 `go_services/bin` |
| `--platform windows\|linux` | exe 后缀与启动脚本格式 |
| `--group N` | 生成的 game / gateway 都带 `-g N`（默认 1） |
| `--weight N` | 生成的 game 都带 `-w N`（默认 1，代表每台 game 的机器权重） |
| `--group-plan SVC:G1,G2,...` | 按实例号逐台指定组号（优先于 `--group`），如 `--group-plan game:1,1,2 --group-plan gateway:1,1,2` |
| `--weight-plan SVC:W1,W2,...` | 按实例号逐台指定 game 权重（优先于 `--weight`），如 `--weight-plan game:1,3,1` |
| `--link` / `--force` | exe 用符号链接 / 允许覆盖非空输出目录 |

### 8.2 完整示例

```bash
# C++ 与 Go exe 目录不同时显式分别指定，一次生成全部服务
python tools/gen_deploy.py --db 1 --game 1 --scene 1 --gateway 1 \
  --login 3 --mail 1 --chat 1 --out deploy_prod --platform linux --force \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin
```

生成 `db1/ game1/ scene1/ gateway1/ login1/ login2/ login3/ mail1/ chat1/`，
每类服务的 `instance_id` 都从 1 开始（按类型自动分块，无需跨服务避让）。

### 8.3 生成物结构

```
deploy_prod/
├── resource/config/config.yml       # instances: 段按实例数重写；不含 groups（分组走启动脚本里的 -g/-w）
├── resource/config/.env             # 共用敏感信息（剔除实例号与两个定位键）
├── resource/config/message_ids.yml  # C++ 必需的消息编号清单
├── script/                     # Lua 脚本（lua.dir: ../script）
├── login1/
│   ├── login-server            # 从 --go-bin-dir 拷贝/链接（C++ 从 --bin-dir）
│   ├── .env                    # 含 GB_INSTANCE_ID / GB_ENV_FILE / GB_CONFIG_FILE
│   └── start.sh                # （Windows 为 start.bat）
├── login2/ ...
├── start_all.sh                # 一键全启（Windows 为 start_all.bat）
├── stop_all.sh                 # 一键优雅关闭（Windows 为 stop_all.bat）
└── README.md                   # 实例端口清单、启停与巡检说明
```

### 8.4 启动脚本解剖

C++ 实例：

```sh
#!/bin/sh
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"
exec "$DIR/gateway_server" -t 4 -i 1 -e "$DIR/.env" -r "/abs/path/deploy_prod/resource" -g 1
```

game 实例的启动命令会再带 `-w <权重>`；组号和权重来自生成本目录时的 `--group` / `--group-plan` / `--weight-plan`。

Go 实例（与 C++ 统一 `-t/-i/-e/-r`，另设三个环境变量供配置加载）：

```sh
#!/bin/sh
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"
export GB_CONFIG_FILE="/abs/path/deploy_prod/resource/config/config.yml"
export GB_ENV_FILE="$DIR/.env"
export GB_INSTANCE_ID=1
exec "$DIR/login-server" -t 5 -i 1 -e "$DIR/.env" -r "/abs/path/deploy_prod/resource"
```

> ⚠️ `-r` / `GB_CONFIG_FILE` 写的是**生成机上的绝对路径**。若把目录拷到另一台机器，
> 请在目标机上重新生成（推荐），或批量改脚本里的路径。
> exe 未编译时启动脚本仍会生成（保留预期文件名），`README.md` 会列出"需自行补齐"的 exe；
> 生成目录的 `README.md` 也会记录 C++ / Go exe 的实际查找来源。

### 8.5 多实例与监控

- 端口 = `port_bases[kind] + app_type * port_stride + (instance_id - 1)`；
  每一类服务都从 `instance_id = 1` 开始，目录序号即实例号，按类型自动分块，互不冲突。
  上面 8.2 的示例端口清单（`deploy_prod/README.md`）：

  | 实例 | instance_id | admin / go_http |
  |---|---|---|
  | db1 | 1 | 30100 (admin) |
  | game1 | 1 | 30200 (admin) |
  | scene1 | 1 | 30300 (admin) |
  | gateway1 | 1 | 30400 (admin) |
  | login1 / login2 / login3 | 1 / 2 / 3 | 18500 / 18501 / 18502 (`go_http`) |
  | mail1 | 1 | 18600 (`go_http`) |
  | chat1 | 1 | 18700 (`go_http`) |

  以生成的 `README.md` 端口清单为准（含 tcp/http/admin/go_http 全部端口）。
- 把新增 admin 端口加进 `prometheus.yml` 的 `gb_server` job、Go 端口加进 `gb_go` job 的
  `static_configs.targets`（上例为 `30100,30200,30300,30400` 与
  `18500,18501,18502,18600,18700`），给 `app` 标签加实例区分，
  再 `promtool check config` + 热加载 Prometheus 配置。
- `python tools/check_health.py --ports 30100,30200,30300,30400` 覆盖全部 C++ 实例；
  Go 实例的 `/healthz`、`/metrics` 由 `gb_go` job 直接抓取。

### 8.6 容量与水平扩容搭配

先看 186 的 Release 实测（2026-01-02）：

- **2000 在线基线**（`42ec0d1` 分片修复前）：`db×1 + login×1 + scene×2 + 1 组(game×2 + gateway×2)`，
  2000 个常驻 echo VU（每个 VU 每轮 2 条业务消息 + 每 5s 一次心跳）跑完 403,919 次请求、0 失败；
  gateway 合计约 1.36 核（峰值 143%）、game 约 0.61 核、整机约 14.6%，echo 稳态入站约 4401 msg/s、
  出站约 8402 msg/s，p95/p99 = 2.0/3.5 ms。该轮每个 C++ 进程的玩家消息集中在 worker 1，
  这是 Snowflake ID 低 10 位为 0 时直接取模导致的，已在 `42ec0d1` 修复。
- **worker 分片修复后**：200 VU / 45s 共 10,380 次全部成功、0 失败；gateway1/2 与 game1/2 的
  worker 1..4 每秒都分到任务（各 worker 约占四分之一），不再只有 worker 1 工作。
- **10,000 在线实测（`42ec0d1`）**：临时拓扑 `5 组 × (game×2 weight=2 + gateway×3) + db×4 + scene×3 + login×1`
  （35 进程，Release，`nofile=1048576`，login 限流临时关闭），300s 缓爬坡、总 420s，
  `@online_echo` 满 2 条业务消息/s/VU + 5s 心跳。10,000 个连接连续保持 118.4s，
  共 3,278,798 次执行 0 失败；echo 2,704,001 次全部成功（p50 1.00ms / p95 2.47ms / p99 6.94ms），
  稳态 echo 约 2.0 万条/s、心跳约 2,000/s。稳态 gateway 合计约 4.66 核、game 2.06 核、
  主机 CPU 均值 50%（峰值 63%，16 逻辑核）、内存约 5.2GB；单个 gateway 峰值 921 连接。
  这说明单台 16 线程主机在该 5 组布局下可稳定承载 1 万在线；1 万以上未测，
  生产仍应按多机/多组做故障域隔离。
- **fd 才是单机连接上限**：1 号 gateway 在 `nofile=1024` 时约 985 个连接就超时；把 C++ 服务
  `nofile` 提到 65535 后 2000 在线稳定。必须持久化，例如 systemd `LimitNOFILE=65535`，
  或在 `quick_start` 前 `ulimit -n 65535`（`ulimit -Sn` 只改当前 shell 软限制）。
- **冷启动认证是另一个瓶颈**：300 VU / 10s 同时注册+登录会把单 db 的 Argon2 核打满；
  登录限流配置又会在 HTTP 层提前 429。压测应使用已注册账号并缓慢爬坡，生产要承接登录洪峰
  则增加 db 实例/worker，而不是只加 gateway。
- **限流可配置**：`login.rate_limit.login_ip/login_user/register_ip` 的 `max/window` 见
  `resource/config/config.yml`，默认仍为 30/10/10 每分钟；`max: 0` 关闭对应维度，
  `SVC_LOGIN_*` / `SVC_REGISTER_*` 环境变量可覆盖。限流按 login 进程独立计数。

**推荐搭配（约 4000 在线，2 个组）**

| 服务 | 实例 × worker | 说明 |
|---|---|---|
| game | 4 × 4（2 组 × 2 台，weight=1） | 每台有效容量 = `capacity_per_game`(1000) × weight；每组 2000 在线 |
| gateway | 6 × 4（2 组 × 3 台） | 与 game 同组；每组 2000 时约 667 连接/台，并留一台滚动重启余量；按 ≤1000 连接/台规划 |
| db | 2 × 2 | 共享 PG/Redis，同属 `db-svc` 队列组；冷启动登录洪峰可再加实例/worker，多实例上线前先在测试环境验证 |
| login | 2–4，前置 LB | 无状态；N 个实例的总 IP 名额约为 N × 单实例配置，严格全局额度应在 LB/统一入口做集中限流 |
| scene | 3 × 2 | 片按 `slice_id` 首写登记到 `<cluster>:slices`；加 scene 只影响新片，旧片不自动迁移 |
| mail / chat | 各 1–2 | 可选高可用，至少各 1 台 |

对应生成命令：

```bash
python tools/gen_deploy.py --db 2 --game 4 --scene 3 --gateway 6 --login 4 --mail 2 --chat 2 \
  --group-plan game:1,1,2,2 --group-plan gateway:1,1,1,2,2,2 \
  --platform linux --bin-dir build/Release/Release/bin --go-bin-dir go_services/bin \
  --out deploy_scale --force
```

上线时注意：

- **别把 2 组方案全堆在 186 单机上**：上表约 50 个 C++ worker 线程（再算 IO/主线程），超过
  186 的 16 个逻辑核预算。按组分摊到独立 app 机，db/login/scene 放共享机或独立机，并按每机
  核数降低 `worker.*`。单机只承接 2000 在线时，现有 `db×1 / login×1 / scene×2 / 1 组(game×2+gateway×2)`
  就够；继续扩优先加第二组 `game×2 + gateway×3`，不要只加 worker。
- **扩容顺序与粘性**：`每组容量 = Σ game(capacity_per_game × weight)`，
  `组数 = ceil(峰值在线 / 每组容量)`，`每组 gateway 数 ≥ ceil(每组容量 / 1000)` 且至少 2（生产 3）。
  已有玩家路由粘在旧 game，加实例/改权重只平滑接新登录；旧玩家迁移要等重登或维护窗口。
- **scene 不是无脑加实例**：片归属由 Redis 首次写入固定，新增 scene 只分配尚未登记的片；
  需要重平衡时在维护窗口清理 `<cluster>:slices` 后重新进入。
- **硬上限**：单集群每类服务最多 100 个实例（`instance_id` 1..100）、单进程 worker 1..64、
  `virtual_nodes` 1..4096；超过要拆 `GB_CLUSTER`。所有应用实例仍共享同一套 PG/Redis/Mongo/NATS/etcd，
  这些中间件必须同步做容量与高可用，否则应用进程先到瓶颈。

---

## 9. 模块九：脚本启动（最后一步）

### 9.1 启动顺序建议

```
中间件（PG/Redis/NATS/etcd） → db → game → scene → gateway → Go（login/mail/chat） → Prometheus → 巡检
```

`db_server` 提供认证接口，先起它；其它进程依赖中间件，中间件会自动重连所以顺序不敏感。

### 9.2 单实例脚本启动

```bat
:: WIN（每个窗口一个进程）
start_process.bat -s db      -t Debug
start_process.bat -s game    -t Debug
start_process.bat -s scene   -t Debug
start_process.bat -s gateway -t Debug
start_process.bat -s login   -t Debug
start_process.bat -s mail    -t Debug
start_process.bat -s chat    -t Debug
```

### 9.3 一键全量启动

```bash
# LINUX：用生成器产物
./deploy_prod/start_all.sh
# 按 db → game → scene → gateway → login → mail → chat 顺序逐个 "<dir>/start.sh" &，最后 wait 前台保持；
# 子进程 pid 写入 .pids / .start_all.pid，Ctrl+C 或 kill -TERM 会向全部实例转发 SIGTERM
```

```bat
:: WIN
deploy_prod\start_all.bat
:: 内部为 start "<label>" cmd /c ""%~dp0<label>\start.bat""，每个实例一个窗口
```

也可以直接用仓库根目录的 `start_all.sh` / `start_all.bat`（不带参数按 `Debug`、`instance_id=1`
启动整套服务；`-t Release` 换构建类型，`-i N` 换实例号，端口提示按 `config.yml` 实时计算）。

后台守护（Linux）：

```bash
nohup ./deploy_prod/start_all.sh > /var/log/gb_server_start.log 2>&1 &
echo $! > /var/run/gb_server.pid
```

### 9.4 优雅关闭

```bash
./deploy_prod/stop_all.sh                     # 推荐：按 .pids 精确 TERM，最多等 15s 后兜底 KILL
# 等价于向 start_all.sh 发 TERM，由它的 trap 向所有实例转发：
kill -TERM $(cat /var/run/gb_server.pid)      # 四阶段关闭状态机，退出码 0
# 仓库根目录整套服务：./stop_all.sh
```

```bat
deploy_prod\stop_all.bat    :: 或根目录 stop_all.bat（taskkill /F）
:: 需要四阶段优雅关闭时，请在各实例窗口按 Ctrl+C
```

`start_all.sh` 的 `trap` 会转发 `SIGTERM` 并等待最多 15 秒，超时才 `KILL`；`stop_all.sh` 在
`.pids` 缺失时只列出相关进程、不误杀其它部署目录的同名进程。不要直接 `kill -9`，会跳过资源清理。

### 9.5 启动后验收（一条流水）

```bash
sleep 3
python tools/check_health.py --ports 30100,30200,30300,30400   # C++ admin；按生成器 README 改
curl -s http://127.0.0.1:9091/api/v1/targets | grep -o '"health":"up"' | wc -l
tail -20 logs/gateway/gateway1_*.log
```

### 9.6 重启 / 回滚

```bash
kill -TERM $(cat /var/run/gb_server.pid) && sleep 2
# 替换二进制与 resource/（resource/config、resource/proto、script/）
nohup ./deploy_prod/start_all.sh > /var/log/gb_server_start.log 2>&1 &
python tools/check_health.py && echo "发布 OK" || echo "发布失败，回退旧二进制/配置"
```

Lua 逻辑可以**不重启**热修：改 `script/` 源文件 → `POST /admin/lua/reload {"dry_run":true}` →
灰度 → 全量；异常 `POST /admin/lua/rollback {}`。

### 9.7 从 0 到启动 · 一页速查（Linux）

```bash
# 1 环境
python3 -m venv ~/.venv && source ~/.venv/bin/activate && pip install conan
# 2 编译
./build.sh
# 3 测试
python tests/scripts/run_tests.py all
# 4 中间件
cd ~/docker && docker compose up -d && cd -
# 5 配置
cp resource/config/.env.example resource/config/.env && $EDITOR resource/config/.env
# 6 监控 token
TOKEN=$(grep -E '^GB_ADMIN_TOKEN=' resource/config/.env | cut -d= -f2)
sudo mkdir -p /etc/prometheus/secrets && printf '%s' "$TOKEN" | sudo tee /etc/prometheus/secrets/admin_token >/dev/null
sudo chmod 644 /etc/prometheus/secrets/admin_token   # 运行 Prometheus 的用户（容器内是 nobody）必须可读
promtool check config deploy/prometheus/prometheus.yml && promtool check rules deploy/prometheus/alert_rules.yml
# 7 生成部署目录
python tools/gen_deploy.py --db 1 --game 1 --scene 1 --gateway 1 --login 3 --mail 1 --chat 1 \
  --bin-dir build/Debug/Debug/bin --go-bin-dir go_services/bin \
  --out deploy_prod --platform linux --force
# 8 脚本启动（停止用 ./deploy_prod/stop_all.sh）
nohup ./deploy_prod/start_all.sh > /var/log/gb_server_start.log 2>&1 & echo $! > /var/run/gb_server.pid
# 9 运维检测（--ports 按 deploy_prod/README.md 的 admin 端口清单调整）
sleep 3 && python tools/check_health.py --ports 30100,30200,30300,30400
# 10 启动 Prometheus（命令见 7.5 Step 4）
```

---

## 10. 排障速查

| 现象 | 先看哪里 |
|---|---|
| 启动即退出，退出码 1 | 启动日志的 fail-fast 原因：缺 `GB_ADMIN_TOKEN` / PG/Redis 口令 / 端口冲突 / yml 非法 |
| `/readyz` 503 | 响应体 `checks` 逐项；再看 `logs/<服务名>/` 下本次启动的日志文件 |
| `/metrics` 401 | Bearer token 与 `.env`/`admin_token` 不一致 |
| Prometheus target DOWN + 401 / refused | token 文件末尾换行 / 容器未用 `--network host` |
| 中间件连不上 | 第 4.3 节自检；进程内会自动重连，看 `gb_redis_connected` 等指标 |
| Lua 改了不生效 | `GET /admin/lua/status` 看 `watch`；`watch=false` 需下发 reload；确认改的是该服务入口（`lua.entry` 或 `server/<服务>/main.lua`）及 `common/` 模块，启动日志有 `entry=` |
| 日志没有 `tid=` | 请求未带 `X-Trace-Id` 且不在带上下文的异步回调内 |
| 改了 `.env` 没变化 | 配置需重启；进程 env 会覆盖 `.env`，检查是否有同名 export |
| 启动即报 `GB_INSTANCE_ID 非法: "0"` | 共用 `.env` 里旧实例号 0 未清；改成 `1` 或删除（新规则 1..100） |
| 端口和预期不一样 | `port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`，看生成器 `README.md` 端口清单 |

---

## 11. 相关文档

| 主题 | 文档 |
|---|---|
| 手册总索引 | [docs/README.md](README.md) |
| 运维手册（端口/发布回滚/FAQ） | [docs/operations/README.md](operations/README.md) |
| 配置说明 | [resource/config/README.md](../resource/config/README.md) |
| 部署生成器 / 巡检脚本 | [tools/README.md](../tools/README.md) |
| Prometheus 接入 | [deploy/prometheus/README.md](../deploy/prometheus/README.md) |
| Grafana 看板接入（预置数据源 / 看板 / compose） | [deploy/grafana/README.md](../deploy/grafana/README.md)、[deploy/prometheus/README.md 第 7 节](../deploy/prometheus/README.md#7-grafana-看板接入) |
| admin / trace / 指标全表 | [cpp_services/base/observability/README.md](../cpp_services/base/observability/README.md) |
| 中间件与自动重连 | [cpp_services/component/middleware/README.md](../cpp_services/component/middleware/README.md) |
| Lua 沙箱与热重载 | [cpp_services/component/script/README.md](../cpp_services/component/script/README.md) |
| Go 服务从零上手 | [go_services/USAGE.md](../go_services/USAGE.md) |
| 测试体系 | [tests/README.md](../tests/README.md) |
| 构建脚本与 profiles | [cmake/README.md](../cmake/README.md)、[profiles/README.md](../profiles/README.md) |
