# 服务器进程（server）

一句话：**4 个 C++ 可执行程序，每个服务收敛在自己的 `server/<svc>/` 目录内**（服务根放 `main.cpp` + `CMakeLists.txt`，`core/` 与 `app/` 是两个模块目录，分片再各自占一个子目录）。
它们都继承 `gb.runtime.app` 模块（`runtime/app/runtime_app-server_app.cppm`）里的 `ServerApp`，共用同一套启动、帧循环、网络与运维管理面。
（登录/邮件/聊天已经是 Go 服务，在 `go_services/`，不在这里。）

## 目录与分片

每个服务一个目录 `server/<svc>/`：

```
server/<svc>/
├── CMakeLists.txt          gb_add_server(<svc>)
├── main.cpp                进程入口（ServerApp 子类）
├── core/                   模块 gb.server.<svc>.core（纯逻辑，可单测）
│   ├── <svc>_core.cppm     主接口（只聚合分片，不限业务）
│   └── <分片>/
│       ├── <分片>.cppm
│       └── <分片>[-<描述>].cpp
└── app/                    模块 gb.server.<svc>.app（运行时装配）
    ├── <svc>_app.cppm      主接口
    └── <分片>/
        ├── <分片>.cppm
        └── <分片>[-<描述>].cpp
```

模块根只放主接口 `<svc>_<kind>.cppm`；每个分片一个以分片名命名的子目录，存放该分片的接口与实现单元。
文件名编码身份：模块根 `<svc>_<kind>.cppm`；分片子目录内直接用分片名命名——`<分片>.cppm` / `<分片>[-<描述>].cpp`（不再重复模块前缀；模块声明仍是 `export module <svc>_<kind> : <分片>;`，app 同理）。

| 服务 | `core/` 分片子目录 | `app/` 分片子目录 |
|---|---|---|
| `db` | `auth_types` / `gateway_directory` / `auth_service` / `player_picker` / `group_ring` / `pg_catalog` / `pg_cluster` / `route_store` / `scene_store` | `application` / `nats_handlers` / `shard` |
| `game` | `state` / `login` / `protocol` / `data` | `application` / `types` / `nats_handlers` / `adapters` / `tcp_handlers` / `shard` / `worker_logic` |
| `scene` | `scene` / `slice_worker` | `application` / `handlers` |
| `gateway` | `game_link` / `forward` / `session` | `application` / `link` / `handlers` / `shard` / `discovery` / `worker_logic` |

外部统一 `import gb.server.<svc>.core;` / `import gb.server.<svc>.app;`；分片之间用 `import :<分片>;`。

## 四个进程

| 目录 | App 类 | APP_TYPE | 做什么 | 业务 TCP / HTTP（实例 1） | admin（实例 1） |
|---|---|---|---|---|---|
| `db/` | `DbServer` | 1 (`APP_DB`) | 数据库服：认证接口 + 共享花名册（NATS） | 11100 / 20100 | 30100 |
| `game/` | `GameApp` | 2 (`APP_GAME`) | 游戏服：玩家表、处理 gateway 转来的客户端消息、掉线移出 | 11200 / — | 30200 |
| `scene/` | `SceneApp` | 3 (`APP_SCENE`) | 场景服：场景/实体分片、经 NATS 收场景事件、掉线移出玩家 | 11300 / — | 30300 |
| `gateway/` | `GatewayApp` | 4 (`APP_GATEWAY`) | 网关：客户端长连接、心跳、会话表、按路由转发给 game/scene | 11400 / — | 30400 |

端口公式 `port_bases[kind] + app_type * port_stride + (instance_id - 1)`；2 号实例就是上表每个端口 +1。

## 启动方式

`main.cpp` 统一写法：

```cpp
int main(int argc, char* argv[]) {
    MyApp app(argc, argv);
    if (app.Init() != 0) return 1;
    app.Run();
    return 0;
}
```

最少参数 `-t <app_type> -r <res_path>`，可选 `-i <实例号 1..100>`、`-e <.env 路径>`。
日常用根目录脚本，例如：

```bash
./start_process.sh -s db      -t Debug
./start_process.sh -s game    -t Debug
./start_process.sh -s gateway -t Debug
```

脚本会检查 `GB_ADMIN_TOKEN` 等必填环境变量，说明见 [运维手册](../../docs/operations/README.md)。

## 四个服务各自做什么

- **db_server**：账号注册/登录/会话校验（[安全模块](../base/security/README.md)），并对外提供共享花名册——
  注册时用 `gb.base.misc` 的雪花生成器（`base/misc/misc-snowflake.cppm`，`APP_DB` + 实例号）分配 `player_id`，登录按 username 查 `players` 取回；
  `player.route.get` 查玩家落在哪个组/哪个 game、`auth.login` 校验密码、`player.route.pick` 选组与最闲 game。
  同时代理场景侧两类 Redis 状态：`<cluster>:slices` 片归属表（`slice.resolve`，一次 Lua 返回权威归属，无 pub/sub）
  与 `<cluster>:player_scene:<player_id>` 玩家当前场景位置（`scene.presence.get/bind/unbind`，覆盖写 + 条件删 + 长 TTL 兜底）。
  `route.pick` 的 game 候选**不读静态实例列表**：`ServiceDirectory` 订阅 etcd 的 `/<cluster>/services/` 全量主键并拉取存量，
  实例上下线与负载变化实时生效（由 shard 0 Worker 驱动，目录快照加锁供各分片与 HTTP 线程并发读）。
  各组权重也不再来自 `config.yml`：`DynamicGroupRing` 把在线 game 的 `weight`（启动参数 `-w`）按 `group` 相加
  并实时重建选组环，新开组只要带新 `-g` 起 game / gateway 即可。
  HTTP `/api/login` 与 `/api/session/verify` 返回的 gateway 地址也从同一份 etcd 快照实时选（先用同一条选组环定组，
  再在该组在线 gate 里选地址，Redis 里缓存的旧地址离线时自动重选），不再在启动时从 config.yml 算死。
  Go 的 `login-server` 就靠这些 NATS 接口完成登录。
- **gateway_server**：管客户端 TCP 会话。首包按 `player_id` 向 db 查路由（`player.route.get`），
  确认属于本组且有对应 game 后绑定会话；之后客户端消息走 TCP 专线转给同组 game（回包按 `sequence` 原路送回），
  邮件/聊天走 NATS 转出去；心跳（ping/pong）和空闲超时踢线在 `GatewayWorkerLogic`；
  会话断开会通知同组 game（TCP）、玩家当前所在的 scene（NATS 组广播）以及 db 删除花名册路由
  （`MT_Route_Del` 带会话 epoch，条件删除；`player_route` 的长 TTL 仅兜底），见 [NATS 路由规范](../../docs/NATS_ROUTING.md)。
  会话按 `player_id` 分片存在对应 Worker，IO 线程断线回调再投递回该 Worker。
  gate 到同组 game 的专线**不读静态端口表**：`GameDiscovery` 订阅 etcd 的 `/<cluster>/groups/<group>/game/` 前缀并拉取存量，
  game 上线自动建连、下线/租约过期自动断开、`tcp_addr` 变化自动重连（由 shard 0 Worker 驱动，见 [架构手册](../../docs/ARCHITECTURE.md)）。
- **game_server**：每个玩家一个 `PlayerTable` 槽位；收到 gateway 转来的消息按玩家分片处理，
  收到离线通知时按 `player_id + epoch` 移出玩家（epoch 不一致说明已被顶号，不误删新会话）。
  登录回包里的同组 gate 地址**不读静态端口表**：`ServiceDirectory` 订阅 etcd 的 `/<cluster>/groups/<group>/gateway/`，
  每次登录实时读取当前在线 gate 列表（gate 扩缩容/下线无需重启 game；由 shard 0 Worker 驱动）。
- **scene_server**：场景与实体按 `scene_id` / 实体分片到 Worker；订阅 `scene.*.broadcast.*` 事件，
  收到 `player.offline` 时只在本片处理，玩家不在本片则按实体路由表转给绑定的 Worker。
  进程级单例 `slice_worker_table.*` 维护「片 ID → Worker」全局映射（首次确定性登记、之后查表、
  迁移时显式 `Rebind`），是 scene 专属业务状态，所以放在本目录而不是 `common/`，
  单测由 `tests/CMakeLists.txt` 显式链接。片 → scene 实例 + KCP 地址的跨进程归属表在 Redis hash
  `<cluster>:slices`（db 的 `scene_store.*` 代理读写，game 每次进场景经 `db.req` 现查，无本地缓存无 pub/sub）；
  玩家当前场景位置由 scene 经 db 写到 `<cluster>:player_scene:<player_id>`（进入/切图覆盖写，离开/离线条件删）。两层别混。

> ⚠️ 现状：gateway 还没有在握手时校验会话 token（没有调用 db 的 `/api/session/verify`），
> 绑定依据是客户端声明的 `player_id`。接鉴权时在 `GatewayHandlers` 首包绑定前加一次校验即可，这是待补项，不是 bug。

## db_server 的 HTTP 接口

基于 `server_http.hpp`，**只收 JSON 请求体、≤ 8 KiB**，端口 20100（实例 1）：

| 接口 | 说明 |
|---|---|
| `POST /api/register` | 注册 |
| `POST /api/login` | 登录，返回 `{gateway, token, expires_in}` |
| `POST /api/session/verify` | 校验会话 token |
| `POST /api/logout` | 注销（幂等） |

密码 Argon2id 存储、会话 token 只存 SHA-256 到 Redis、登录注册有限流，详见 [安全模块](../base/security/README.md)。

## 每个进程都有管理面

三个探针免鉴权，其余要 Bearer token：

```bash
curl http://127.0.0.1:30400/healthz          # 存活（gateway 实例 1）
curl http://127.0.0.1:30400/readyz           # 就绪（未就绪 503）
curl -H "Authorization: Bearer $GB_ADMIN_TOKEN" http://127.0.0.1:30400/metrics
curl -X POST -H "Authorization: Bearer $GB_ADMIN_TOKEN" \
  http://127.0.0.1:30400/admin/lua/reload -d '{}'
```

监听地址是 `GB_BIND_IP`（常见 `0.0.0.0`，内网访问，不要暴露公网）。端点全集见 [可观测模块](../base/observability/README.md)。

## 构建约定

服务根 `CMakeLists.txt` 只调 `gb_add_server(<svc>)`，一次生成 `gb_server_<svc>_core`、`gb_server_<svc>_app` 与 `<svc>_server` 三个 target；
源文件按模块声明自动归属（`GLOB_RECURSE CONFIGURE_DEPENDS` 会收拢子目录），新增/移动文件不需要改 CMakeLists。
见 [构建配置](../../cmake/README.md)。
