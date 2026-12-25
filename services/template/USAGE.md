# Go 服务模板 · 使用手册（从零跑起来）

> 这份文档只讲**怎么用**：装什么、配哪里、怎么启动、怎么验证、出问题怎么查。
> 设计说明、目录分层、30 字节 Meta 线协议与接口细节见 [README.md](README.md)；
> 全项目手册总索引见 [docs/README.md](../../docs/README.md)。

---

## 0. 一分钟看懂

`services/template` 是一个能直接跑的 Go 服务骨架：**HTTP 进、NATS 出**，用来承载支付、
渠道回调、运营后台这类"放 Go 更合适"的业务，与 C++ 主服务器只通过 NATS 消息和少量 HTTP 交互。

配置不用单独准备一份：它和 C++ 共用项目根的 `res/config/.env`（敏感信息）与
`res/config/config.yml`（结构 + 端口表）。Go 侧没有命令行参数，靠三个环境变量定位实例：

```
GB_CONFIG_FILE  → 用哪份 config.yml
GB_ENV_FILE     → 用哪份 .env
GB_INSTANCE_ID  → 我是第几个实例（决定端口）
```

启动流程固定为：加载并校验配置 → 连 NATS → 注册处理器 → 监听 HTTP → 收到 SIGINT/SIGTERM 优雅退出。

---

## 1. 前置条件

| 项 | 要求 | 怎么检查 |
|---|---|---|
| Go | 1.26+（`nats.go v1.56` 要求） | `go version` |
| NATS | 有一个可达的 NATS 服务 | `nc -zv 192.168.31.186 4222` 或看 `GB_NATS_URL` |
| 配置 | 根 `res/config/.env` 已按 `.env.example` 填好 | `ls res/config/.env`；缺了就 `cp res/config/.env.example res/config/.env` 并填值 |
| 工具 | `curl`（验证接口）、`python3`（部署生成） | `curl --version`、`python3 --version` |

> 只是跑单元测试不需要 NATS：`cd services/template && go test ./...`。

---

## 2. 第一次跑起来（推荐：接根配置）

以下在项目根目录 `/d/work_space/gb_server`（Linux 上为 `~/workspace/gb_server`）执行。

**步骤 1｜确认根配置里的 NATS 地址**

```bash
grep -E "^GB_NATS_URL=|^GB_BIND_IP=" res/config/.env
# 期望：GB_NATS_URL=nats://192.168.31.186:4222
```

**步骤 2｜构建**

```bash
cd services/template
go build -trimpath -o bin/template-server ./cmd/server
```

**步骤 3｜启动（三个环境变量显式指定）**

```bash
GB_CONFIG_FILE="$PWD/../../res/config/config.yml" \
GB_ENV_FILE="$PWD/../../res/config/.env" \
GB_INSTANCE_ID=1 \
./bin/template-server
```

Windows PowerShell：

```powershell
$env:GB_CONFIG_FILE = "$PWD\..\..\res\config\config.yml"
$env:GB_ENV_FILE    = "$PWD\..\..\res\config\.env"
$env:GB_INSTANCE_ID = "1"
.\bin\template-server.exe
```

启动日志应出现 `服务已启动 http=[::]:18800 nats=... queue=template-svc`。
`18800` 来自 `port_bases.go_http + type_slot(256) * port_stride + (GB_INSTANCE_ID - 1)`，**不是** `SVC_HTTP_ADDR`。

> 也可以不显式给 `GB_CONFIG_FILE`：程序会从当前目录向上最多 6 层找 `res/config/config.yml`，
> `.env` 默认取 yml 同目录那份。显式指定更适合排障和部署。

**步骤 4｜验证**

```bash
curl -i http://127.0.0.1:18800/healthz                 # 200
curl -i http://127.0.0.1:18800/readyz                  # NATS 已连上才 200
curl -i -X POST http://127.0.0.1:18800/api/v1/echo -d 'hello'
# 200，body 回显 hello，响应头带 X-Request-ID
```

---

## 3. 三种启动方式（按场景选）

### A. 本地最快：纯环境变量模式

不接根配置、不放 `config.yml`，程序自动回退到纯 env 模式（端口由 `SVC_HTTP_ADDR` 决定）：

```bash
cd services/template
SVC_NATS_URL=nats://192.168.31.186:4222 SVC_HTTP_ADDR=127.0.0.1:18080 go run ./cmd/server
```

适合临时调接口；**不适合生产**，因为端口不走统一端口表，也没有端口冲突校验。

### B. 接根配置（推荐，与 C++ 一致）

见第 2 节。端口 `18000 + 8 * port_stride + (GB_INSTANCE_ID - 1)`（实例 1 为 `18800`），NATS 地址来自 `config.yml` 的 `nats.url: "${GB_NATS_URL}"`。

### C. 多实例 / 生产：用部署生成器

```bash
# 在项目根目录执行；生成 template1/ template2/ 两个实例
python tools/gen_deploy.py --template 2 --platform linux \
  --go-bin-dir services/template/bin --out deploy/ --force

# 与 C++ 服务一起一次性生成（C++ 和 Go 的 exe 目录分开指定）
python tools/gen_deploy.py --login 3 --template 1 --platform linux --out deploy_prod --force \
  --bin-dir build/Debug/Debug/bin --go-bin-dir services/template/bin

./deploy/template1/start.sh     # 18800
./deploy/template2/start.sh     # 18801
```

生成器会做四件事：重写 `deploy/res/config/config.yml` 的 `instances:` 段（`template: [1, 2]`）、
写共用 `res/config/.env`、为每个实例写专属 `.env`（含 `GB_INSTANCE_ID` 与两个路径）、
生成 `start.sh`（导出三个变量后 `exec`）。生成结果里还有 `README.md` 端口清单与 `start_all.sh`。

> exe 路径：`--bin-dir` 指定 C++ exe（默认 `build/Debug/Debug/bin`），`--go-bin-dir` 指定 Go exe
> （不指定时自动依次查 `--bin-dir` 与 `services/template/bin`）。生成器会把 exe 拷贝/链接到各实例目录，
> 所以无需先手工把 `template-server` 拷进 C++ 构建目录。

只跑 Go 单实例时也可以在模板目录里用封装好的目标：

```bash
cd services/template && make deploy      # 等价于 go build + gen_deploy.py --template 1 --go-bin-dir <CURDIR>/bin
```

> 若 exe 未编译，生成器仍会产出可用的启动脚本，并在生成目录的 README 里列出"缺少 exe（用 --bin-dir / --go-bin-dir 指定）"，
> 把二进制补进对应实例目录即可。

---

## 4. 配置改哪里

### 4.1 三处来源与优先级

| 优先级 | 来源 | 放什么 |
|---|---|---|
| 1（最高） | 进程环境变量 | 容器/CI 注入同名变量即可**覆盖** `.env` 中的值，无需改文件 |
| 2 | 实例 `.env`（`GB_ENV_FILE` 指定） | 敏感信息、Go 特有参数、**实例号与两个路径**；缺省来源 |
| 3 | `config.yml` | 结构配置；值用 `${KEY}` 引用上面两层解析出的键 |
| 4 | 代码默认值 | 最后兜底 |

> 定位键 `GB_CONFIG_FILE` / `GB_ENV_FILE` 自身只从进程环境读取（必须先找到配置文件）；
> C++ 的 `-e` / `-i` 命令行参数同样属于显式覆盖，优先级高于上面两层。

`${KEY}` 缺 key 会立即启动失败，错误信息形如
`config.yml: nats.url 引用了未定义的键 ${GB_NATS_URL}`。

### 4.2 完整 key 清单

**定位 / 实例键**（每个实例不同，别写进共用 `res/config/.env`）

| key | 默认 | 说明 |
|---|---|---|
| `GB_CONFIG_FILE` | 向上 6 层找 `res/config/config.yml` | config.yml 路径 |
| `GB_ENV_FILE` | `config.yml` 同目录 `.env` | .env 路径 |
| `GB_INSTANCE_ID` | `1` | 实例号 1..100（每类服务从 1 起，决定端口块内偏移） |

**共用敏感键**（根 `res/config/.env`，C++/Go 同一份）：`GB_BIND_IP`、`GB_NATS_URL`、
`GB_PG_*`、`GB_REDIS_*`、`GB_ETCD_URL`、`GB_ADMIN_TOKEN`。Go 直接用到的是 `${GB_NATS_URL}`。

**Go 特有 `SVC_*`**（示例见 [.env.example](.env.example)，可放 `.env` 或进程环境，进程环境优先）

| key | 默认值 | 说明 |
|---|---|---|
| `SVC_NAME` | `template` | 服务名 / NATS 客户端名；缺省取 `service_types.256.name` |
| `SVC_NATS_QUEUE` | `template-svc` | 队列组，同服务多实例共享做负载均衡 |
| `SVC_REQUEST_TIMEOUT` | `2s` | 一次 NATS 请求超时 |
| `SVC_SHUTDOWN_TIMEOUT` | `10s` | 优雅退出上限 |
| `SVC_LOG_LEVEL` | `info` | debug / info / warn / error |
| `SVC_NATS_URL` | `nats://127.0.0.1:4222` | 仅 `nats.url` 缺失时兜底 |
| `SVC_HTTP_ADDR` | `:8080` | **仅纯 env 回退模式生效**；有 config.yml 时被忽略 |

### 4.3 端口公式

```
port = port_bases[kind] + type_slot(app_type) * port_stride + (instance_id - 1)
     = port_bases.go_http + type_slot(256) * port_stride + (GB_INSTANCE_ID - 1)
     = 18000 + 8 * 100 + (GB_INSTANCE_ID - 1)
     = 18800 + (GB_INSTANCE_ID - 1)
```

`config.yml` 对应片段（**改基准端口改这里**）：

```yaml
port_stride: 100
port_bases:
  go_http: 18000
service_types:
  256: { name: template, kind: go, kinds: [go_http] }
instances:
  template: [1]        # 加实例就加号，如 [1, 2]
```

加载器会展开全部 `(app_type, kind, instance_id)` 并校验**端口全局唯一**；
`instances.template` 里没有当前 `GB_INSTANCE_ID` 时，启动会报
`未找到端点: app_type=256, kind=go_http, instance_id=N`。

### 4.4 实例 `.env` 长什么样（生成器产物）

```dotenv
# 由 tools/gen_deploy.py 生成：template2 实例专属配置
GB_BIND_IP=127.0.0.1
GB_NATS_URL=nats://192.168.31.186:4222
...（其余共用敏感信息）...
SVC_NAME=template
SVC_NATS_QUEUE=template-svc
SVC_REQUEST_TIMEOUT=2s
SVC_SHUTDOWN_TIMEOUT=10s
SVC_LOG_LEVEL=info
GB_INSTANCE_ID=1
GB_ENV_FILE=/path/to/deploy/template2/.env
GB_CONFIG_FILE=/path/to/deploy/res/config/config.yml
```

改 `.env` / `config.yml` 后**必须重启进程**（只有 Lua 脚本支持热重载）。

---

## 5. 用完怎么验证

| 命令 | 期望 | 说明 |
|---|---|---|
| `GET /healthz` | 200 | 存活探针，不检查下游 |
| `GET /readyz` | 200 / 503 | 503 表示 NATS 未连接 |
| `POST /api/v1/echo -d 'hello'` | 200，回显 `hello` | 走 HTTP → NATS `template.cmd.echo` → 回包 |
| `POST /api/v1/events/demo -d 'x'` | 202 | 发布异步事件 `template.evt.demo` |
| `POST /api/v1/webhook/{channel}` | 200 | 模板，**未验签未落库**，接真实渠道前必须补全 |

响应都带 `X-Request-ID`（透传或自动生成），访问日志是单行 JSON。
NATS 错误映射：超时 504 / 无响应者或未连接 503 / 其他 502。

**与 C++ 联调**：C++ `NatsManager` 会在每条消息 body 前拼 30 字节 `gb::Meta`，
Go 侧用 `internal/protocol` 的 `Unwrap`/`Wrap` 处理，`natsclient.Handle`、`Call`、
`PublishEvent` 已封装好。subject 常量集中在 [internal/protocol/subjects.go](internal/protocol/subjects.go)；

```cpp
// C++ 侧调用示例（subject 与 Go 侧常量保持一致）
NatsManager::Instance()->Request<Resp>("template.cmd.echo", meta, req);
```

body 编码由接口契约决定：对接 C++ protobuf 接口时是序列化后的 proto 字节
（契约放 `res/proto/<domain>.proto`），纯内部接口可用 JSON。

---

## 6. 容器部署

`Dockerfile` 是多阶段静态构建、`distroless` 非 root 运行，`EXPOSE 18800`，并预设：

```dockerfile
ENV GB_CONFIG_FILE=/app/res/config/config.yml
ENV GB_ENV_FILE=/app/res/config/.env
```

```bash
cd services/template
docker build -t gbserver/template .
docker run --rm -p 18800:18800 \
  -v /path/to/res/config:/app/res/config:ro \
  gbserver/template
```

多实例再注入 `-e GB_INSTANCE_ID=2` 并映射对应端口（18801）。
**口令/IP 只放在挂载的 `.env` 里，不进镜像**；也可以用 `file:PATH` 走 Docker secrets。

---

## 7. 用模板新建一个服务（例如 `pay`）

```bash
cp -r services/template services/pay
cd services/pay
# 1. go.mod：module gbserver/services/template → gbserver/services/pay
# 2. 全局替换 import 路径
grep -rl 'gbserver/services/template' . | xargs sed -i 's#gbserver/services/template#gbserver/services/pay#g'
# 3. internal/protocol/subjects.go：登记 pay.cmd.* / pay.evt.*
# 4. internal/service：写真实业务（渠道调用、幂等、落库）
# 5. internal/httpapi：改路由；internal/config：改默认值
# 6. 改 SVC_NAME、config.yml 里 service_types 的 Go 保留位与 instances 段，再接入启动脚本/编排
```

约定见 [services/README.md](../README.md)：目录名小写，subject 用
`<domain>.cmd.<action>` / `<domain>.evt.<event>`，跨服务 proto 契约放 `res/proto/<domain>.proto`。

---

## 8. 排障 FAQ

| 现象 | 原因 | 处理 |
|---|---|---|
| `配置校验失败: config.yml: xxx 引用了未定义的键 ${KEY}` | `.env` 缺该 key，进程环境里也没有 | 注入同名进程环境变量，或在 `.env` 补 `KEY=...` |
| 端口是 `:8080`，配置像没生效 | 没找到 `config.yml`，静默回退纯 env 模式 | 显式设 `GB_CONFIG_FILE`，看启动日志里的 `http=` |
| `未找到端点: app_type=256, kind=go_http, instance_id=N` | `instances.template` 未含该实例号 | 在 `config.yml` 的 `instances` 段补号，或改 `GB_INSTANCE_ID` |
| `config.yml: 端口冲突 18800 — ...` | 端口表里两个端点撞了 | 调 `port_bases` / `port_stride` 或实例号 |
| `readyz` 返回 503 | NATS 未连上 | 检查 `GB_NATS_URL` / 网络；运行期断线由客户端自动重连（等待 2s、抖动 0.5–2s） |
| `启动失败: 配置校验失败: SVC_REQUEST_TIMEOUT 必须大于 0` | duration 写错（如 `2` 而非 `2s`） | 用 Go duration 格式：`2s` / `500ms` |
| 生成目录里 `start.sh` 提示 exe 找不到 | 未编译或 `--bin-dir` / `--go-bin-dir` 指错 | `make build` 后重跑生成器（必要时显式传 `--go-bin-dir`），或把 exe 放进实例目录 |
| Windows 上 `make deploy` 找不到 exe | Go 构建产物需带 `.exe` | Makefile 已按 `OS=Windows_NT` 自动切换 `BIN` |
| 交叉生成时启动脚本里是 Windows 反斜杠路径 | 在 Windows 上生成了 `--platform linux` 的脚本 | 在目标平台（Linux 31.186）上执行生成，路径才正确 |

---

## 9. 命令速查

```bash
cd services/template
go test ./...                                   # 单测（不需要 NATS）
go vet ./...                                    # 静态检查
make build                                      # 构建
make run                                        # 直接跑（走默认配置查找）
make test-nats NATS_URL=nats://host:4222        # 需要真实 NATS 的集成测试
make deploy                                     # 生成单实例部署目录
make docker                                     # 构建镜像
python3 tools/gen_deploy.py --template 2 --platform linux --force   # 项目根执行：两个 Go 实例
python3 tools/gen_deploy.py --login 3 --gateway 1 --template 1      # C++ 与 Go 混合部署
```

---

## 10. 相关文档

- [Go 模板设计说明与接口表](README.md)（本目录）
- [Go 服务目录约定与通信方式](../README.md)
- [配置说明：.env + config.yml、端口公式、多实例](../../res/config/README.md)
- [工具手册：gen_deploy.py / check_deps.py](../../tools/README.md)
- [运维手册：启动前置、端口总表、排障](../../docs/operations/README.md)
- [全项目手册总索引](../../docs/README.md)
