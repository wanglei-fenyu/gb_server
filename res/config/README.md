# 运行配置（res/config）

一句话：**`.env` 存敏感信息，`config.yml` 存结构，`${KEY}` 把两者连起来**。
口令、IP、密钥、URL 不写进 `config.yml`，只在 `.env` 里维护一份（C++ 与 Go 服务共用）。

## 目录里有什么

| 文件 | 作用 | 入库 |
|---|---|---|
| `.env.example` | 敏感信息模板，列出全部 `GB_*` / `SVC_*` 键，值为空或占位 | ✅ |
| `.env` | 实际值（口令、IP、token、URL），**不入库**，由 `.gitignore` 忽略 | ❌ |
| `config.yml` | 结构配置：端口表、实例表、中间件段、日志、会话、Lua | ✅ |

启动时通过 `-r <res_path>` 指定资源根目录，程序读 `<res>/config/config.yml` 与 `<res>/config/.env`。
部署生成器 `tools/gen_deploy.py` 会按实例数量重写 `instances:` 段，并为每个实例生成专属 `.env`。

## 取值规则（C++ / Go 完全一致）

1. **进程环境变量优先**，`.env` 兜底（容器 / CI 注入同名变量即可覆盖文件中的值；也可不放 `.env` 直接注入）
2. `config.yml` 的值用 `${KEY}` 引用 `.env`；支持递归展开（最多 8 层）
3. 缺 key 立即 **fail-fast**，错误信息含 `config.yml: <yml 路径> 引用了未定义的键 ${KEY}`
4. `file:PATH` 仍可作为 Docker secrets 通道（见 [通用工具 config_value](../../src/misc/README.md)）
5. 历史 `env:VAR` 写法保留兼容，等价于 `${VAR}`

首次使用：

```bash
cp res/config/.env.example res/config/.env
# 填入 GB_ADMIN_TOKEN（≥16 字符）、GB_PG_PASSWORD、GB_REDIS_PASSWORD、各 HOST / URL
```

`.env` 里 `GB_ADMIN_TOKEN` 为空或短于 16 字符时进程启动失败；`db_server` 还要求 PG / Redis 口令非空。
`start_process.bat/.sh` 启动前会检查 `.env` 是否存在。

## config.yml 主要段落速查

```yaml
bind_ip: "${GB_BIND_IP}"          # 不再区分 Windows / Linux
port_stride: 100                  # 每类服务预留 100 个端口
port_bases:                       # 按端点类别分带，彼此不重叠
  tcp: 11000
  http: 20000
  admin: 30000
  go_http: 18000
service_types:                    # 键 = APP_TYPE 位掩码；kinds = 该类监听的端点
  8: { name: login, kind: cpp, kinds: [tcp, http, admin] }
instances:                        # 每类服务要启动的实例号（从 1 开始）
  login: [1]
admin:    { token: "${GB_ADMIN_TOKEN}" }
pgsql:    { host: "${GB_PG_HOST}", port: "${GB_PG_PORT}", ... }
redis:    { host: "${GB_REDIS_HOST}", password: "${GB_REDIS_PASSWORD}", ... }
nats:     { url: "${GB_NATS_URL}", ... }
etcd:     { url: "${GB_ETCD_URL}" }
session:  { ttl_sec: 86400 }
log:      { level: info, dir: log4, ... }
lua:      { watch: false, debug: false, dir: ../script, entry: "" }   # entry 留空按服务推导 server/<service>/main.lua
```

### 各段详细说明去哪查

| 段 | 文档 |
|---|---|
| `log:` | [日志模块](../../src/log/README.md) |
| `lua:` | [Lua 与热重载](../../src/script/README.md)（脚本分层见 [script/README.md](../../script/README.md)） |
| `admin:` / `port_bases.admin` | [可观测模块 admin 管理面](../../src/observability/README.md) |
| `pgsql:` / `redis:` / `nats:` / `etcd:` | [中间件模块](../../src/middleware/README.md) |
| `session:`、token 规则 | [安全模块](../../src/security/README.md) |
| 端口总表、发布与排障 | [运维手册](../../docs/operations/README.md) |
| 分层与依赖守卫 | [工具手册](../../tools/README.md) |

## 端口公式

```
port = port_bases[kind] + type_slot(app_type) * port_stride + (instance_id - 1)
```

- `type_slot(app_type)` = `APP_TYPE` 中唯一 bit 的序号：`1→0, 8→3, 32→5, 128→7, 256→8`（Go 服务用保留位 `256`）
- `kind` ∈ `tcp / http / admin / go_http`；每类服务在 `service_types.<type>.kinds` 中声明自己监听哪些端点
- `instance_id` **从 1 开始**（1..100），每一类服务都独立编号，同类中第 N 个实例端口依次 +1；
  因不同服务类型之间隔着 `port_stride=100`，**无需手工排端口，也不会跨类型撞车**
- 加载器会展开全部 `(app_type, kind, instance_id)` 并校验：**端口全局唯一**、
  `app_type` 必须是单个 bit、`instances` 里的服务名必须在 `service_types` 登记，冲突直接 fail-fast

单实例（instance_id = 1）端口：

| 进程 | APP_TYPE | type_slot | 业务 TCP | 业务 HTTP | admin（GB_BIND_IP，默认 0.0.0.0） |
|---|---|---|---|---|---|
| db_server (APP_DB_MGR) | 1 | 0 | 11000 | 20000 | 30000 |
| login_server | 8 | 3 | 11300 | 20300 | 30300 |
| scene_server (APP_SPACE) | 32 | 5 | 11500 | — | 30500 |
| gateway_server | 128 | 7 | 11700 | — | 30700 |
| Go template | 256 | 8 | — | 18800 (`go_http`) | — |

例如 `login` 三个实例：`11300/20300/30300`、`11301/20301/30301`、`11302/20302/30302`；
`gateway` 三个实例：`11700/30700`、`11701/30701`、`11702/30702`。

> admin 只绑回环地址，外部访问走 SSH 隧道或本机反代，不要暴露公网。

## 多实例部署

`tools/gen_deploy.py` 按每类服务从 1 开始的实例号生成目录与端口清单（已保证全局无冲突）：

```
deploy/
  res/config/config.yml     # instances: 段按实例数重写
  res/config/.env           # 共用敏感信息
  login1/  login_server(.exe)  .env  start.sh|start.bat
  login2/  ...
  start_all.sh|start_all.bat   # 一键全启（按 dbmgr → space → login → gateway → template）
  stop_all.sh|stop_all.bat     # 一键优雅关闭
  README.md                 # 端口清单与启停/巡检说明
```

```bash
python tools/gen_deploy.py --login 3                    # 3 个 login
python tools/gen_deploy.py --service gateway:2 --platform linux
# C++ 与 Go exe 目录不同时分别指定，一次生成含 Go 的完整部署目录
python tools/gen_deploy.py --login 3 --template 1 \
    --bin-dir build/Debug/Debug/bin --go-bin-dir services/template/bin
```

exe 路径由 `--bin-dir`（C++，默认 `build/Debug/Debug/bin`）与 `--go-bin-dir`（Go，默认依次查 `--bin-dir` 和 `services/template/bin`）指定，
生成器会把 exe 拷贝/链接到各实例目录。启动脚本带 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <res>`；Go 服务改用
`GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 环境变量。
Linux 的 `start_all.sh` 会把子进程 pid 写入 `.pids`，收到 `Ctrl+C` / `SIGTERM` 时向全部实例转发 `SIGTERM`（最多等 15s 后兜底 KILL）；
`stop_all.sh` 据此优雅关闭。端口参数由生成器从 `config.yml` 的 `port_stride` / `port_bases` 读取并校验与 `service_types` 一致，
不与配置漂移。详见 [工具手册](../../tools/README.md)。

## 需要注意

- 修改 `config.yml` / `.env` 需要重启进程；只有 Lua 脚本逻辑支持热重载。
- 配置非法（缺 key、坏 YAML、非法级别/布尔/大小、路径穿越、端口越界或冲突）在启动阶段 fail-fast。
- 旧 `server_config.xml` / `nats_config.xml` 已删除，`UIR_TYPE` 的 win/linux 区分也已取消。
