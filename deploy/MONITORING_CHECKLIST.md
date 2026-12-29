# 监控栈上线操作清单（Prometheus + Grafana）

> 适用：Linux 单机/内网环境（例如 192.168.31.186），监控本机已启动的 gb_server 进程。
> 相关细节：[Prometheus 接入说明](prometheus/README.md)、[Grafana 资源说明](grafana/README.md)、[部署目录说明](README.md)。

以下所有命令默认在仓库根目录执行（`cd ~/workspace/gb_server`）。

## 0. 准备（只需做一次）

```bash
# 生成/补全 resource/config/.env（随机 GB_ADMIN_TOKEN、GB_ADVERTISE_IP 等）
# 同时写入 deploy/prometheus/secrets/admin_token（644 权限、无换行；容器内 Prometheus 以 nobody 运行，不能是 600）
./tools/init_env.sh          # 或 python3 tools/init_env.py

# 核对 token 一致（末尾必须无换行）
tr -d '\r\n' < deploy/prometheus/secrets/admin_token \
  | diff - <(grep '^GB_ADMIN_TOKEN=' resource/config/.env | cut -d= -f2-) && echo TOKEN_OK
```

## 1. 编译并启动业务服务

```bash
# Go 服务（login/mail/chat）
cd go_services && make build && cd ..

# C++ 产物位置：build/Debug/Debug/bin/{db,game,scene,gateway}_server

# 核对布局与端口 → 后台启动 → 查看状态
./quick_start.sh plan
./quick_start.sh start -b
./quick_start.sh status       # 期望 10/10 RUNNING（1db/2game/2scene/2gate/login/mail/chat）
```

端口规律：`port = port_bases[kind] + app_type * port_stride + (instance_id - 1)`，`instance_id` 从 1 开始。

| 服务 | 实例 1 | 实例 2 |
|---|---|---|
| db admin | 30100 | — |
| game admin | 30200 | 30201 |
| scene admin | 30300 | 30301 |
| gateway admin | 30400 | 30401 |
| login/mail/chat go_http | 18500 / 18600 / 18700 | 各 +1 |

上表是端口公式可展开的所有实例号，也与当前 `tools/quick_start.py` 的 LAYOUT 一致：
`db1 / game1,2 / scene1,2 / gateway1,2 / login1 / mail1 / chat1`（10 个进程），
其中 7 个 C++ 进程的 admin 端口（30100、30200/30201、30300/30301、30400/30401）
在 `prometheus.yml` 中各有对应 target，`scene2` 对应 `127.0.0.1:30301`。

快速确认端口监听：

```bash
ss -ltnp | grep -E ':(30100|3020[01]|3030[01]|3040[01]|18500|18600|18700)\b'
```

> C++ admin 端口由 `instance_id` 递增；`quick_start.sh plan` 表里的 `admin` 列可核对每个实例的实际端口。
> 修改过 `.env` 的 token 后，必须重启业务服务才能生效。

## 2. 启动 Prometheus + Grafana

```bash
# 可选：设置 Grafana 管理员密码（不设默认 admin）
export GB_GRAFANA_PASSWORD='你的强口令'

# 默认 3300（避开 3000 被占）；要换端口用 GB_GRAFANA_PORT 指定
GB_GRAFANA_PORT=3001 docker compose -f deploy/grafana/docker-compose.yml up -d

docker compose -f deploy/grafana/docker-compose.yml ps
docker logs --tail 20 gb-prometheus
docker logs --tail 20 gb-grafana
```

说明：
- `host` 网络仅 Linux 原生 Docker 可用；Docker Desktop 请按 [prometheus/README.md 第 7.2 节](prometheus/README.md#72-方式-b手工容器--已有-grafana) 的方式 B。
- 若之前手工起过同名容器：`docker rm -f gb-prometheus gb-grafana`。
- `GB_GRAFANA_PASSWORD`、`GB_GRAFANA_PORT` 等 env 只在**重建容器**时生效（`up -d` 会重建，`restart` 不会）。

## 3. 验收

```bash
# 1) 抓取目标是否全 up（按 LAYOUT 共 10 个：7 C++ + 3 Go；含 scene1/2）
curl -s http://127.0.0.1:9091/api/v1/targets \
  | python3 -c "import sys,json;[print(t['labels']['job'],t['labels']['instance'],t['labels'].get('instance_name',''),t['health'],t.get('lastError','')) for t in json.load(sys.stdin)['data']['activeTargets']]"

# 2) 有真实指标（不是只有 up）
curl -s 'http://127.0.0.1:9091/api/v1/query?query=gb_go_build_info' | head -c 300

# 3) 告警规则已加载
curl -s http://127.0.0.1:9091/api/v1/rules | grep -o '"name":"[^"]*"'

# 4) 片归属表 + 玩家场景位置在 Redis（db 代理读写）+ AOF 已开
redis-cli -h 127.0.0.1 CONFIG GET appendonly        # 期望 yes
redis-cli -h 127.0.0.1 HLEN <cluster>:slices               # 跑过进场景后 > 0
redis-cli -h 127.0.0.1 HGETALL <cluster>:slices            # field=slice_id，value=SliceRoute JSON
redis-cli -h 127.0.0.1 KEYS '<cluster>:player_scene:*'        # 在线玩家在场景内时存在；离开/离线即删
```

预期：
- 第 1 条共 10 行，全部 `up`，`lastError` 为空（`gb_server` job 7 行 + `gb_go` job 3 行）。
- 第 3 条能看到 `TargetDown`、`LoginFailedBurst`、`RateLimitBurst`。
- 第 4 条 `appendonly=yes`；`<cluster>:slices` 为持久归属表，`<cluster>:player_scene:*` 为玩家当前位置（覆盖写 + 条件删 + 7 天兜底 TTL）。

打开 Grafana：
- 浏览器 `http://<本机IP>:3300`（或 `GB_GRAFANA_PORT` 指定的端口）；打不开用 SSH 隧道
  `ssh -L 3300:127.0.0.1:3300 <user>@<host>` 后访问 `http://127.0.0.1:3300`。
- 登录 `admin` / `GB_GRAFANA_PASSWORD`（未设则 `admin`）。
- **Dashboards → gb_server** → 《gb_server 运行总览》《Go 服务运行总览》。

> 指标按首次使用出现：刚启动无流量时很多面板会暂时 No data，跑一次登录/业务请求后再看。
> 《gb_server 运行总览》末行「抢占式线程池」的启用状态 / 配置线程数 / 队列积压是启动即登记的 gauge：
> 默认 `thread_pool: {}` 下全为 0；只给某服务配了线程数时该服务显示 1 / N，其余仍为 0。
> 任务速率与耗时分位只在真的投递过任务后才有数据。

## 4. 常见问题

| 现象 | 原因 / 处理 |
|---|---|
| target `401` / `403` | `admin_token` 与 `.env` 的 `GB_ADMIN_TOKEN` 不一致（注意末尾换行），或服务未重启未加载新 token |
| target `unable to read authorization credentials ... permission denied` | `admin_token` 权限 600 且属主不是容器用户：容器内 Prometheus 以 `nobody`(65534) 运行；`chmod 644 deploy/prometheus/secrets/admin_token`（或 `sudo chown 65534:65534`），然后 `restart prometheus` |
| target `connection refused` | 对应服务未启动 / admin 端口未监听；用 `ss -ltnp` 核对；确认容器使用 host 网络 |
| target 数量与 LAYOUT 不符 | `prometheus.yml` 的 `static_configs` 必须与 `tools/quick_start.py` 的 LAYOUT 同步：当前是 db1(30100)、game1/2(30200/30201)、scene1/2(30300/30301)、gateway1/2(30400/30401) + Go 3 个；改 LAYOUT 加/删实例后同步改这里并 reload |
| 某个 2 号实例 target down | 实际只启动了单实例；删掉对应 target，或保留作占位告警（`GbServerTargetDown` 会持续 critical） |
| Grafana 端口 3300 被占用 | `ss -ltnp \| grep ':3300\b'` 看占用者；改 `GB_GRAFANA_PORT=3001` 后重新 `up -d` |
| Grafana 改密码/端口不生效 | env 改动需重建容器：`docker compose ... up -d`；重置数据卷：`down` 后 `docker volume rm gb-monitoring_gb-grafana-data` |
| 看板聚合了 game1+game2 | 现版《gb_server 运行总览》按 `instance_name` 展示，可用顶部 `实例` 变量单选 game2；Go 服务看《Go 服务运行总览》 |

## 5. 停止

```bash
docker compose -f deploy/grafana/docker-compose.yml down
./quick_start.sh stop
```
