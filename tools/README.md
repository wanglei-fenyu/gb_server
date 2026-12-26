# 工具与第三方源码（tools）

一句话：**构建/开发用的辅助脚本和随仓库携带的第三方源码**，不参与主服务器业务逻辑编译。

## 目录里有什么

| 路径 | 作用 |
|---|---|
| `gen_dev_certs.sh` / `.bat` | 生成**开发/测试用** CA + server + client 证书（SAN 含 `localhost/127.0.0.1`，默认 825 天） |
| `conan/` | Conan 相关辅助文件 |
| `protoc` / `protoc.exe` | protobuf 编译器，用来从 `res/proto/*.proto` 生成 `protobuf/msg.pb.{h,cc}` |
| `luasocket/` | LuaSocket 源码（LuaPanda 调试器依赖 `socket.core`） |
| `utf8.py` | 源码编码辅助脚本 |
| `check_deps.py` | 模块依赖方向检查（防劣化守卫） |
| `gen_deploy.py` | 生成多实例部署目录（`config.yml` / `.env` / exe / 启动脚本） |
| `check_health.py` | 一键巡检所有进程的 admin 探针 / metrics / version |

## 最常用的：生成开发证书

```bash
tools/gen_dev_certs.sh     # Windows: tools\gen_dev_certs.bat
```

生成物落在 `res/ssl/`，该目录下的 `*.key/*.crt/*.csr/*.srl/*.pem` 已被 `.gitignore` 忽略，
**禁止入库**。说明见 [res/ssl/README.md](../res/ssl/README.md)。

> ⚠️ 旧证书与旧口令 `fengyu` 曾进入 Git 历史，需要人工轮换；生产证书应由部署系统在部署期注入，
> 不要用这个脚本生成生产凭据。见 [安全模块](../src/security/README.md)。

## 重新生成 protobuf 代码

`res/proto/*.proto` 改动后，用 `tools/protoc` 重新生成 `protobuf/msg.pb.cc` / `msg.pb.h`；
Go 侧产物在 `go_services/protobuf/`，由 `res/proto/proto_go.sh`（Windows `proto_go.bat`）用
`protoc-gen-go` 生成。一次生成两套用 `res/proto/proto.sh` / `proto.bat`。
C++ 生成文件会被各可执行目标通过 `collectAllSrcFiles` 一并编译，见 [构建配置](../cmake/README.md)；
Go 生成物由 `go_services/go.mod` 管理，见 [Go protobuf 生成物](../go_services/protobuf/README.md)。

## 多实例部署生成：`gen_deploy.py`

按 `port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`
为每一类服务从 1 开始编号（按类型自动分块、互不冲突），
生成 `config.yml`（`instances:` 段）、共用 `.env`、每个实例目录（exe + 专属 `.env` + 启动脚本）
和端口清单。敏感信息只在 `.env`，yml 用 `${KEY}` 引用，与 C++ / Go 加载器语义一致。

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
| `--config` / `--env` | 源 `config.yml` / `.env`（默认 `res/config/` 下） |
| `--bin-dir DIR` | **C++** 可执行文件目录（默认 `build/Debug/Debug/bin`） |
| `--go-bin-dir DIR` | **Go** 可执行文件目录；不指定时依次查 `--bin-dir` 与 `go_services/bin` |
| `--platform windows\|linux` | 决定 exe 后缀与启动脚本格式（默认按当前系统） |
| `--link` / `--force` | exe 用符号链接 / 允许覆盖非空输出目录 |

> 生成器把 exe 拷贝（或 `--link` 符号链接）到各实例目录，启动脚本使用 `%~dp0<exe>` / `$DIR/<exe>`；
> 只要 `--bin-dir` / `--go-bin-dir` 找得到，无需手工把 Go exe 拷进 C++ 构建目录。
> `port_stride` / `port_bases` 从源 `config.yml` 读取，并校验 `service_types` 的 `name` / `kinds`
> 与生成器内置服务表一致，端口参数不会与配置漂移。

生成物示例（`--login 3`）：

```
deploy/
  res/config/config.yml   # instances: login: [1, 2, 3]
  res/config/.env         # 共用敏感信息
  login1/ login-server(.exe)  .env  start.sh|start.bat
  login2/ ...   login3/ ...
  start_all.sh|start_all.bat   # 一键全启（按推荐顺序）
  stop_all.sh|stop_all.bat     # 一键优雅关闭
  README.md               # 实例端口清单、启停与巡检说明
```

C++ / Go 服务的启动脚本统一带 `-t <APP_TYPE> -i <实例号> -e <实例 .env> -r <res>`，
Go 服务同时设置 `GB_CONFIG_FILE` / `GB_ENV_FILE` / `GB_INSTANCE_ID` 供配置加载使用。
Linux 的 `start_all.sh` 把子进程 pid 写入 `.pids` / `.start_all.pid`，收到 `Ctrl+C` / `SIGTERM`
即向全部实例转发 `SIGTERM`（最多等 15s 后兜底 `KILL`）；`stop_all.sh` 据此精确关闭，
不会误杀其它部署目录的同名进程。Windows 的 `stop_all.bat` 用 `taskkill /F`（控制台程序无法优雅 TERM，
需要四阶段关闭请在各窗口按 Ctrl+C）。详见 [配置说明](../res/config/README.md)。

## 运维巡检：`check_health.py`

对每个 admin 端口依次检查 `/healthz`、`/livez`、`/readyz`（免鉴权）与
`/metrics`、`/version`（Bearer），只用 Python 标准库、跨平台。
**默认端口按 `res/config/config.yml` 动态展开**（`port_bases.admin` + `app_type * port_stride` + 实例号 - 1，
多实例自动覆盖并标注 `login1` 等实例名），解析不到配置才回退到单实例内置值：

```bash
python tools/check_health.py                         # 默认 = config.yml 全部实例的 admin 端口
python tools/check_health.py --ports 30400,30401,30402,30300,30200,30100
python tools/check_health.py --token-file deploy/prometheus/secrets/admin_token --json
```

token 取值顺序：`--token` > `--token-file` > `GB_ADMIN_TOKEN` 环境变量 >
`deploy/prometheus/secrets/admin_token` > `res/config/.env` 的 `GB_ADMIN_TOKEN`。
退出码 `0` 全通过、`1` 有 FAIL、`2` 参数错误；适合放 cron / systemd timer / CI 冒烟。
完整接入方式见 [全流程教程·运维检测](../docs/DEPLOY_GUIDE.md)。

## 模块依赖方向检查：`check_deps.py`

所有可执行目标都用 CMake 的 `collectAllSrcFiles` 把 `src/` 下每个源文件全量 glob 进来，
**构建系统里没有模块边界**。这个脚本用静态扫描守住依赖方向：

```bash
python tools/check_deps.py              # 报告：跨模块边、禁止边、头文件双向 include、向上边
python tools/check_deps.py --strict     # 出现违规返回 1，适合放 pre-commit / CI
python tools/check_deps.py --upward     # 列出所有"低层引用高层"的边
```

分层（低层不得引用高层）：

| 层 | 模块 | 说明 |
|---|---|---|
| L0 | `define` `misc` `log` `buffer` `timer` `ctrl` `observability` `security` | 基础与横切能力，各层都会用 |
| L1 | `network` `worker` `script` `middleware` | 能力层 |
| L2 | `app` | 编排层（进程入口、配置解析） |

脚本里三类清单要一起维护：

- `FORBIDDEN_EDGES` —— 已经切断的反向依赖，重新加回来即告警；
- `ALLOWED_EXCEPTIONS` —— 现存且经评估保留的向上边，每条都写了原因（如 timer 注册胶水、
  admin 管理面复用 HTTP 层、日志前缀取 `trace::Current()`）；
- `ALLOWED_HEADER_CYCLES` —— 头文件级双向 include 白名单，目前为空，新增任何一对都报警。

> 现状（2026-12-25）：304 条项目内 include、211 条跨模块边、8 条向上边全部登记在案、
> 0 对头文件双向 include、严格模式通过。它防的是"新增反向依赖"，**不等于**已经拆出静态库边界；
> 真正让边界变成编译期约束，需要按 [构建脚本](../cmake/README.md) 把 `src/` 拆成
> `core/net/middleware/script/obs` 几个静态库。

## 需要注意

- `tools/luasocket/` 是第三方源码目录，里面自带 `README`，不要手动改。
- `socket.core` 只在开发模式（`debug=true`）被 `Worker::SetupScript` 加载，用于 LuaPanda 调试器；
  生产沙箱下不加载，见 [Lua 与热重载](../src/script/README.md)。

## 相关文档

- [开发证书说明](../res/ssl/README.md)
- [构建脚本与 profiles](../cmake/README.md)、[Conan profiles](../profiles/README.md)
- [运维手册](../docs/operations/README.md)
