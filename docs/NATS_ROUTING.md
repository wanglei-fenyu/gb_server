# NATS 消息路由规范

这份文档回答三个问题：**一条消息该发给谁、订阅时怎么写、出问题怎么兜底**。C++、Go、Lua 三端都按同一套规则拼 subject，共享测试契约在 `tests/fixtures/nats_subjects.yml`。

---

## 1. 先记住一句话：投递方式由订阅方决定

发布方永远只有 `Publish`（发消息）和 `Request`（等回复）两个动作，不新增 `Broadcast()` 之类的接口，也不在消息头里加标记。区别全在**接收方怎么订阅**：

| 语义 | 订阅方式 | 效果 | 典型场景 |
|---|---|---|---|
| 任意一个实例 | 带队列名（队列组） | 同队列所有成员合计只收一份 | db、mail、chat 等无状态服务 |
| 固定实例 | 实例订阅自己的专属 subject | 只到这个实例 | game、scene 等有状态服务 |
| 广播 | 不带队列名 | 每个订阅进程各收一份 | 配置刷新、公告、缓存失效 |

队列组名统一 `<服务名>-svc`（例如 `db-svc`、`mail-svc`），和 Go 的 `SVC_NATS_QUEUE` 默认值一致。带队列名与不带队列名可以同时挂在同一个 subject 上：队列组正常分活，旁路监听（监控/审计）也能收到一份，互不影响。

## 2. Subject 命名规则

| 目标 | 模板 | 例子 | 订阅方式 |
|---|---|---|---|
| 固定实例 | `gb.<svc>.<group>.<instance>.<action>` | `gb.game.1.3.player.login` | 实例精确订阅自己的 |
| 任意实例 | `gb.<svc>.<action>` | `gb.db.mail.send` | 队列组 `<svc>-svc` |
| 全体某类服务 | `gb.<svc>.broadcast.<topic>` | `gb.game.broadcast.reload` | 各实例普通订阅 |
| 组内某类服务 | `gb.<svc>.<group>.broadcast.<topic>` | `gb.game.1.broadcast.evt` | 组内实例按自己的组号拼出来订阅 |
| 组内所有服务 | `gb.group.<group>.broadcast.<topic>` | `gb.group.1.broadcast.evt` | 组内 game + gateway 普通订阅 |

规则：

- `broadcast`、`group`、`all` 是保留词，不能当服务名，也不能出现在动作/主题的任意一段。
- 组号、实例号必须是正整数；任意实例的动作首段不能是纯数字（否则解析时和组号混淆）。
- 通配符 `*` / `>` **只能出现在订阅端**，发布永远发具体 subject。想收所有组的事件，订阅 `gb.game.*.broadcast.evt` 即可。
- 历史 subject（`gb.auth.*`、`gb.player.*`、`mail.cmd.send`、`chat.cmd.message`）保持原样不改名，不走 `ParseSubject` 的业务解析，只按"投递方式"归入上表：`gb.player.load` 这类是任意实例 + 队列组。
- 固定实例的通道前缀 `gb.game.<group>.<instance>` 单独由 `InstancePrefix` 生成，后面再接 `.player.login` 这类动作。

## 3. 三端 API 对照

| 能力 | C++（`NatsManager`） | Lua（`nats` 表） | Go（`natsclient`） |
|---|---|---|---|
| 广播订阅 | `Subscribe(subject, handler)` | `nats.Subscribe(subject, fn[, mode])` | `Handle(subject, "", h)` |
| 队列订阅 | `Subscribe<Proto>(...)` 或 `QueueSubscribe(subject, queue, handler)` | `nats.QueueSubscribe(subject, queue, fn[, mode])` | `Handle(subject, queue, h)` |
| 分片订阅（多逻辑 Worker） | `RegisterShardSlot(subject, queue, worker_index, key_of, handler)` | `nats.SubscribeSharded(subject, queue, fn[, mode])` | 无（Go 服务单进程处理，按队列组扩实例） |
| 发布 | `Publish(subject, meta, ...)` | `nats.Publish(subject, meta_bytes, ...)` | `Publish / PublishEvent` |
| 请求 | `Request<Proto>(...)` / `AsyncRequest` | `nats.AsyncRequest(...)` / `nats.Await` | `Call(...)` |

`NatsManager::Subscribe(subject, queue, handler)` 也有对应的队列重载；类型化版本 `QueueSubscribe<Proto>(subject, queue, cb)` 与 `Subscribe<Proto>` 解码规则相同，只是多传队列名。旧的两参数 `Subscribe(subject, handler)` 语义保持不变。

Subject 构造器位置：

- C++：`src/misc/nats_subject.h/.cpp`（命名空间 `gb::nats`）
- Go：`go_services/internal/common/msgids/nats_subject.go`

## 4. 改动带来的两个行为变化

1. **同一 subject 可以多次订阅、互不覆盖。** 每条 NATS 订阅分配唯一 ID，回调按 ID 找自己的 handler，不再按 subject 反查。同一 Worker 上同时挂广播 + 队列、或者两个重叠通配符（如 `gb.game.*.broadcast.evt` 和 `gb.game.1.broadcast.evt`），每条订阅各自触发一次，符合 NATS 原生语义。
2. **db 的 7 个订阅已切到队列组 `db-svc`。** 同一条请求只会被一个 db 实例处理。注意升级时不要新旧混跑：旧版 db（广播订阅）和新版（队列组）同时在线，一条消息会被旧版每个实例各处理一遍、队列组再处理一份，必须整类 db 一起重启。

## 5. 多逻辑 Worker 分片（进程内）

队列组解决的是"多个进程不重复干活"；进程内部，每个 C++ 服务还可以按 `res/config/config.yml` 的 `worker.<service>` 起多个逻辑 Worker（1..64，缺省 1）。现在的配置是 `db: 2`、`game: 4`、`scene: 2`、`gateway: 4`。

- **Worker 编号**：Normal Worker 下标 1..N，主线程 Worker 下标 0 只处理 `user_unique_id == 0` 的系统消息和框架任务。
- **状态按片拆开**：`gb::ShardSet<T>` 每片建一个独立对象，只有所属 Worker 线程访问，热路径不用加锁。确有跨线程只读的计数（比如 game 汇总各片玩家数）用原子变量。
- **路由和 NATS 用同一套取模**：`ShardIndexOf(key, N) = key % N`，对应 Worker 下标 `shard + 1`。Router 的 Stateless 选 Worker 规则和 `ShardWorkerIndex(key, N)` 是一回事，所以同一个玩家不管从 TCP 来还是从 NATS 来，都落在同一个 Worker 上。
- **处理器表按 Worker 槽位分开**：`NetworkManager` 内部每个槽位一份 Listen/RPC 表，注册时按当前线程所属 Worker 归位（主线程/无归属 = 槽位 0）。查找时先查目标 Worker 的槽位，没注册再回退槽位 0，兼容全局处理器和单测。`NetworkManager::Freeze()` 会逐槽位做只读快照；热重载改处理器时写时复制替换快照。
- **进程级只建一条 NATS 订阅**：各 Worker 在自己的 `OnStartup`（或 Lua 入口）里调用 `RegisterShardSlot` 登记自己槽位的 handler；`ServerApp::OnStartup()` 等所有槽位登记完后调一次 `ActivateSharded()`，对每个 `(queue, subject)` 只建一条 NATS 订阅。消息到达后按 `key_of(meta, body)` 算出 key，选中目标 Worker，再 `PostToWorker` 到对应线程执行该槽位 handler。
  - key 取不到（或等于 0）时在 Normal Worker 之间轮询；
  - key 提取函数抛异常时回退 `meta.user_unique_id`；
  - 目标槽位没登记 handler 时回退槽位 0；
  - 没有 Normal Worker 的环境（Lua 单测 runner）登记即自动激活，消息在槽位 0 执行；
  - 同一 Worker 同 `(queue, subject)` 再登记会替换槽位 handler，不会多建一条订阅；
  - `queue` 传空串表示不进队列组，但同一进程仍只有一条订阅。

各服务现在的分片范围：

| 服务 | 分片状态（每片一份） | 全进程共享（只读或自带同步） | NATS 订阅与 key |
|---|---|---|---|
| gateway | `SessionTable` / `PendingReplyTable` / `GatewayHandlers` | `ForwardRouter`、`GameLinkManager`（game 专线，回包按 uid 回到对应分片） | 不订阅 NATS，只接 TCP；TCP 处理器校验 `meta.user_unique_id == msg.player_id()`，不一致丢弃 |
| game | `PlayerTable` / `GateSelector` / `GameLoginService` / `GameNatsHandlers` / `GameTcpHandlers` | 路由/配置等只读依赖 | `gb.game.<group>.<instance>.player.login`（不进队列组，subject 本身按实例隔离）；key 取 `PlayerLoginReq.player_id`，解析不到用 `meta.user_unique_id`；TCP 同样校验 meta 与消息体玩家 ID 一致 |
| db | `RouteTable`（内部加锁，防 Redis 异步回调与 Worker 线程并发） | `AuthService`、`RouteStore`、`PlayerPicker`、运行时配置 | 7 个 subject 都用队列组 `db-svc`；key 取请求体里的 `player_id`；register/login 只带 username，用 `MakePlayerId(username)` 对齐 route.*，保证同一玩家始终同一片 |
| scene | `SceneShard`（按场景 Owner 分片，每片 `SceneInstance` + 玩家归属，同场景玩家同线程） | `SceneHandlers` 只持有分片状态引用；广播只在本 Worker 内遍历 | 玩家消息走 TCP；离线通知订阅 `gb.scene.<group>.broadcast.player.offline`（scene 未分组时为通配 `gb.scene.*.broadcast.player.offline`），key 取 `PlayerOfflineNotify.player_id`，先按实体路由表转发到玩家绑定的场景 Owner Worker 再 `EvictPlayer`；未绑定的玩家直接忽略 |

两个实际约束：

- 负载上报只报一次：game 的 etcd 负载上报只在 shard 0 的 `OnTick` 里周期执行，取数时汇总所有分片的 `PlayerTable::Size()`（原子计数）。
- `meta.user_unique_id` 和消息体里的 `player_id` 必须一致：TCP 入口（gateway / game）会校验，不一致直接丢弃并计数，避免用路由键分片后 handler 操作到另一个玩家的数据。

**有状态服务（scene）用实体路由表，不按 uid 取模：**

- scene 进程的 `Router` 策略是 `Stateful`（`SceneApp::OnInit` 在创建 Worker 之前设置），`entity_route_table_` 存 `player_id -> 场景 Owner Worker`。
- 场景归属固定：`OwnerShard = scene_id % N`、`OwnerWorker = OwnerShard + 1`；一个 Worker 可以托管多张场景，同场景所有玩家都在同一个 Worker 线程里，场景内广播/交互不用加锁。
- 进场景/切场景：玩家还没绑定，入口消息 `scene_client_msg` 通过 `Router::AllowUnboundTypes({MT_Scene_ClientMsg})` 先按 `uid % N` 兜底落到任意 Worker；处理器读消息体 `scene_id` 算出 Owner，不是自己的就 `Post` 到 Owner Worker。Owner Worker 加入场景后调 `SubmitBindSingle(player_id, owner_worker, on_applied)`；主线程在 `FreezeEntityRoutes()` 里排干队列、发布快照，**发布后**才执行回调、回 enter ack（避免 ack 先于绑定导致后续消息被丢）。
- 绑定生效后，该玩家的场景动作/离开消息由实体表直接打到 Owner Worker；离开时 `SubmitUnbind` 生效后回 ack，换场景则由旧 Owner 先摘掉玩家再向新 Owner 发起进场景并重绑。
- 场景切图（跨 scene 实例）按约定走 NATS，不需要 scene 之间建 TCP 直连。
- 玩家离线清理：gateway 检测到断线（TCP 关闭 / 心跳漏报 / idle 超时）后，同组 game 走 TCP 专线 `MT_Game_PlayerOffline`（29）移出 `PlayerTable`（带 epoch 防顶号误删）；scene 走 NATS 组广播 `gb.scene.<group>.broadcast.player.offline`（`MT_Scene_PlayerOffline`=30，构造器 `ScenePlayerOfflineSubject(group)`）。scene 不参与 `groups:` 分组配置（`RuntimeConfig::GroupOf` 只识别 game/gateway），所以 scene 侧用 `ScenePlayerOfflineSubscribeSubject(group)`：有组号时精确订阅，组号 <= 0 时通配订阅 `gb.scene.*.broadcast.player.offline`；收到通知后按 `player_id` 投片，再经实体路由表转发到实际托管该玩家的场景 Owner Worker 执行 `EvictPlayer` + `SubmitUnbind`，不在任何场景则计入 `gb_scene_offline_ignored_total` 后忽略（场景内清理计 `gb_scene_offline_removed_total`，gateway 发送计 `gb_gateway_offline_notify_total{target="game|scene",result=...}`，game 处理计 `gb_game_player_offline_total{result=...}`）。
- 注意：NATS 分片订阅（`RegisterShardSlot`）仍按 `ShardIndexOf` 取模，不查实体路由表；如果以后 scene 也要从 NATS 收玩家消息，需要另加「按实体表解析目标 Worker」的回调，或保持玩家消息只走 TCP 入口。

新增 C++ 服务要支持多 Worker，按这个顺序接：在 `OnServerInit()` 里按 `WorkerShardCount()` 构建 `ShardSet<T>`；覆写 `CreateWorkerLogic(shard_index, shard_count)` 返回该片的逻辑；在 `OnStartup()` 里取自己那片，注册 TCP 处理器（自动落到当前 Worker 槽位）或调用 `RegisterShardSlot(..., CurrentWorkerIndex(), key_of, handler)`。有状态服务再在 `OnInit()` 里把 Router 设为 `Stateful`、给入口消息登记兜底类型，并用 `SubmitBindSingle/SubmitUnbind` 维护实体归属。只改 `config.yml` 的 `worker.<service>` 不会热生效，要重启对应服务实例。

## 6. 广播的边界与坑

- **不保证送达**：Core NATS 是 at-most-once，实例当时离线或重连中就会漏。重要变更别只靠广播：启动时拉一次全量状态，广播只做增量通知；要可靠落盘再考虑 JetStream。
- **广播不要等回执**：`Request` 只针对固定实例或任意实例，收到第一份回复就结束。要收集多个实例的回执需要单独做 scatter-gather（各自回 `gb.reply.<request_id>`），目前未封装。
- **防止自激**：广播 handler 里不要再往同一个 subject 发布；发布方如果需要知道自己发的广播，在消息体里带 origin 实例号并跳过自己。
- **组归属在启动时确定**：组内广播的订阅在进程启动时按自己所在组拼 subject；改分组后需要重启实例（启服面板改分组会自动重启受影响实例）。
- **未分组服务订阅组广播**：scene 不在 `groups:` 里，没有自己的组号；gateway 仍按自己所属组发布 `gb.scene.<group>.broadcast.player.offline`，scene 用通配 `gb.scene.*.broadcast.player.offline` 接所有组的事件，靠本地状态判断是否实际托管该玩家（不会误删别的组的玩家）。

## 7. 路由失效兜底

- **登录链路（已实现）**：login 调 `gb.game.<g>.<i>.player.login` 遇到 `503 No Responders` 或超时（目标 game 挂了/重启中），会：
  1. 调 `gb.player.route.del` 清掉 Redis/内存花名册里的旧路由（幂等，失败不阻断）；
  2. 调 `gb.player.route.pick` 并带上 `exclude_game_instance=<刚失败的实例>`；
  3. 用新实例再试一次（最多一次）。若 db 没有别的可用实例，或选回来还是同一个实例，直接返回 503 `no game available`，不会无限打转。
- db 侧 `route.pick` 在两处配合：粘性检查会忽略指向被排除实例的旧记录；候选节点里跳过被排除的实例。
- **gateway 转发链路**：目前仍只做同组校验，路由指向的 game 不在本组链路表里时直接丢弃并记日志（不自动重选，因为换 game 需要重新走登录加载玩家状态，只换转发目标不安全）。客户端重新登录时会走上面的登录兜底，自然修复。

## 8. 新增服务 / 新增事件怎么加

1. 在 `res/config/config.yml` 的 `service_types` 与 `instances` 里加服务类型/实例；需要通道路由的补 `message_routes`。
2. 无状态服务订阅时统一用 `QueueSubscribe(subject, QueueName("<svc>"), ...)`；有状态服务用 `InstancePrefix("<svc>", group, instance)` 拼自己的专属 subject。
3. 广播事件统一走 `BroadcastSubject / GroupBroadcastSubject / GroupAllBroadcastSubject`，不要手写字符串。
4. 如果新增了命名形态，先改 `tests/fixtures/nats_subjects.yml`，让 C++ 和 Go 单测同时通过。

## 9. 相关文件与测试

- `src/misc/nats_subject.h/.cpp`、`tests/unit/nats_subject_test.cpp`
- `go_services/internal/common/msgids/nats_subject.go`、`nats_subject_test.go`
- 共享契约：`tests/fixtures/nats_subjects.yml`
- 多逻辑 Worker：`src/worker/sharding.h`、`src/network/manager/network_manager.cpp`、`src/middleware/nats/nats_manager.cpp`、`server/*/*_shard.h`、`tests/unit/sharding_test.cpp`
- scene 实体路由与分片：`server/scene_server/scene_shard.*`、`scene_handlers.*`、`SceneWorkerLogic.*`、`tests/unit/scene_shard_test.cpp`
- 运行期实体绑定：`src/network/router/router.*`（`SubmitBindSingle` / `SubmitUnbind` / `AllowUnboundTypes` / `FreezeEntityRoutes` 回调）
- 队列订阅集成测试：`tests/lua/integration/nats_test.lua`（"queue subscribe load balances and coexists with broadcast"、"subscribe sharded registers slot and replaces handler"）
- 路由兜底：`go_services/internal/modules/login/login.go`、`server/db_server/db_nats_handlers.cpp`、`res/proto/msg.proto`
