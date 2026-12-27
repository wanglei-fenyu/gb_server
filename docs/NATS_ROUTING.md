# NATS 消息路由

这篇回答三个问题：**一条消息该发给谁、subject 怎么写、发不出去怎么兜底**。
C++、Go、Lua 三端按同一套规则拼 subject，共享测试契约在 `tests/fixtures/nats_subjects.yml`。

## 1. 先记住一句话：发给谁，由订阅方决定

发布方永远只有两个动作：`Publish`（发出去不管）和 `Request`（发出去等一个回复）。
没有 `Broadcast()` 之类的接口，消息头里也不加“这是广播”的标记。区别全看**接收方怎么订阅**：

| 想要的效果 | 订阅方式 | 结果 | 典型场景 |
|---|---|---|---|
| 同类服务里随便一个实例处理 | 带队列名（队列组） | 整队合计只收一份 | db、mail、chat |
| 必须到某个固定实例 | 订阅自己的专属 subject | 只有它收到 | game、scene |
| 谁都通知一声 | 不带队列名 | 每个订阅进程都收一份 | 配置刷新、公告、缓存失效 |

队列组名统一叫 `<服务名>-svc`（如 `db-svc`、`mail-svc`）。带队列名和不带队列名可以同时挂在一个
subject 上：队列组正常分活，旁路的监听（监控/审计）也能收到一份，互不影响。

## 2. subject 怎么写

| 目标 | 模板 | 例子 | 订阅方式 |
|---|---|---|---|
| 固定实例 | `gb.<服务>.<组>.<实例>.<动作>` | `gb.game.1.3.player.login` | 实例订阅自己的 |
| 任意实例 | `gb.<服务>.<动作>` | `gb.db.mail.send` | 队列组 `<服务>-svc` |
| 全体某类服务 | `gb.<服务>.broadcast.<主题>` | `gb.game.broadcast.reload` | 各实例普通订阅 |
| 组内某类服务 | `gb.<服务>.<组>.broadcast.<主题>` | `gb.game.1.broadcast.evt` | 组内实例按自己的组号订阅 |
| 组内所有服务 | `gb.group.<组>.broadcast.<主题>` | `gb.group.1.broadcast.evt` | 组内 game + gateway 订阅 |

规则：

- `broadcast`、`group`、`all` 是保留词，不能当服务名，也不能出现在动作/主题里。
- 组号、实例号必须是正整数；“任意实例”的动作第一段不能是纯数字（否则解析时会和组号混淆）。
- 通配符 `*` / `>` **只能用在订阅端**，发布永远发具体 subject。想收所有组的事件，订阅 `gb.game.*.broadcast.evt`。
- 历史 subject（`gb.auth.*`、`gb.player.*`、`mail.cmd.send`、`chat.cmd.message`）保持原名，
  不走 `ParseSubject` 解析，只按上面的投递方式归类（如 `gb.player.load` 是“任意实例 + 队列组”）。
- 固定实例的前缀 `gb.game.<组>.<实例>` 用 `InstancePrefix` 生成，后面再接 `.player.login` 这类动作。

## 3. 三端怎么写

| 能力 | C++（`NatsManager`） | Lua（`nats` 表） | Go（`natsclient`） |
|---|---|---|---|
| 广播订阅 | `Subscribe(subject, handler)` | `nats.Subscribe(subject, fn[, mode])` | `Handle(subject, "", h)` |
| 队列订阅 | `QueueSubscribe(subject, queue, handler)` | `nats.QueueSubscribe(subject, queue, fn[, mode])` | `Handle(subject, queue, h)` |
| 分片订阅（多 Worker） | `RegisterShardSlot(subject, queue, worker_index, key_of, handler)` | `nats.SubscribeSharded(subject, queue, fn[, mode])` | 无（Go 单进程，靠多实例 + 队列组） |
| 发布 | `Publish(subject, meta, ...)` | `nats.Publish(subject, meta_bytes, ...)` | `Publish / PublishEvent` |
| 请求 | `Request<Proto>(...)` / `AsyncRequest` | `nats.AsyncRequest(...)` / `nats.Await` | `Call(...)` |

带类型的 `Subscribe<Proto>` / `QueueSubscribe<Proto>` 只是多了一步自动解码，规则一样。
subject 构造器在：

- C++：`src/misc/nats_subject.h/.cpp`（命名空间 `gb::nats`）
- Go：`go_services/internal/common/msgids/nats_subject.go`

## 4. 两个容易踩的变化

1. **同一个 subject 可以订阅多次，互不覆盖。** 每次订阅有独立 ID，回调按 ID 找自己的 handler。
   同一 Worker 上同时挂广播和队列，或者两个重叠的通配符，每条订阅各触发一次（和 NATS 原生行为一致）。
2. **db 已经切到队列组 `db-svc`。** 同一条请求只会被一个 db 实例处理。
   升级时别新旧混跑：旧版 db 是广播订阅，和新版一起在线会导致一条消息被处理多遍，要整类 db 一起重启。

## 5. 多 Worker 怎么分片

队列组解决的是“多个进程不重复干活”；进程内部，每个 C++ 服务还可以按 `config.yml` 的
`worker.<服务>` 起多个逻辑 Worker（1..64，默认 1）。当前是 db:2、game:4、scene:2、gateway:4。

- **编号**：普通 Worker 是 1..N；主线程 Worker 是 0，只管 `user_unique_id == 0` 的系统消息和框架任务。
- **状态按片拆**：`gb::ShardSet<T>` 每片一个独立对象，只有所属 Worker 线程访问，正常路径不用加锁；
  确实要跨线程只读的汇总（如 game 汇总各片玩家数）用原子变量。
- **TCP 和 NATS 用同一套取模**：`ShardIndexOf(key, N) = key % N`，对应 Worker 下标 `shard + 1`。
  所以同一个玩家无论从 TCP 来还是 NATS 来，都落在同一个 Worker 上。
- **处理器表按槽位分**：`NetworkManager` 每个槽位一份 Listen/RPC 表；注册时按当前线程所属 Worker 归位，
  查找时先查目标槽位，没有就回退槽位 0（兼容全局处理器和单测）。

NATS 订阅不是每个 Worker 各建一条。各 Worker 在启动时调 `RegisterShardSlot` 只**登记**自己槽位的 handler，
`ServerApp::OnStartup()` 等登记完后调一次 `ActivateSharded()`，对每个 `(queue, subject)` 只建**一条**订阅。
消息到了以后按 `key_of(meta, body)` 算出目标 Worker，再 `PostToWorker` 交过去。细节兜底：

- 取不到 key（或为 0）→ 在普通 Worker 里轮询；
- `key_of` 抛异常 → 回退用 `meta.user_unique_id`；
- 目标槽位没登记 → 回退槽位 0；
- 没有普通 Worker（Lua 单测）→ 登记即生效，在槽位 0 执行；
- 同一 Worker 重复登记同一个 `(queue, subject)` → 替换 handler，不多建订阅；
- `queue` 传空串 → 不进队列组，但同进程仍只有一条订阅。

各服务当前的分片范围：

| 服务 | 每片一份的状态 | 全进程共享 | NATS 订阅与 key |
|---|---|---|---|
| gateway | `SessionTable` / `PendingReplyTable` / `GatewayHandlers` | `ForwardRouter`、`GameLinkManager`（链路表由 etcd `/gb/groups/<group>/game/` 发现维护）、`GameDiscovery` | 不订阅 NATS；TCP 处理器校验 `meta.user_unique_id == msg.player_id()`，不一致丢弃 |
| game | `PlayerTable` / `GateSelector` / `GameLoginService` / `GameNatsHandlers` / `GameTcpHandlers` | 路由/配置等只读依赖、`ServiceDirectory`（同组 gateway 目录，登录时实时读） | `gb.game.<组>.<实例>.player.login`（不进队列组）；key 取 `PlayerLoginReq.player_id`，解析不到用 `meta.user_unique_id` |
| db | `RouteTable`（内部加锁，防异步回调与 Worker 并发） | `AuthService`、`RouteStore`、`PlayerPicker`、运行时配置、`ServiceDirectory`（etcd 中全部服务实例目录：route.pick 读 game，HTTP 登录/会话校验读 gateway） | 7 个 subject 都用队列组 `db-svc`；key 取请求体 `player_id`；register/login 只有 username，用 `MakePlayerId(username)` 对齐路由 |
| scene | `SceneShard`（按场景 Owner 分片，同场景玩家在同一线程） | `SceneHandlers` 只持引用；广播只在本 Worker 内遍历 | 玩家消息走 TCP；离线通知见下 |

两个硬约束：

- 负载上报只报一次：game 的 etcd 负载上报只在 shard 0 的 `OnTick` 里做，取数时汇总所有分片的玩家数。
- `meta.user_unique_id` 和消息体里的 `player_id` 必须一致：gateway / game 的 TCP 入口会校验，
  不一致直接丢弃并计数，避免用路由键分片后操作到另一个玩家的数据。

**有状态服务（scene）不按 uid 取模，按实体路由表找 Worker：**

- scene 的 Router 是 `Stateful`，`entity_route_table_` 存 `player_id -> 场景 Owner Worker`。
- 场景归属固定：`OwnerShard = scene_id % N`，`OwnerWorker = OwnerShard + 1`。一个 Worker 可托管多张场景，
  同场景所有玩家都在同一线程里，场景内交互不用加锁。
- 进场景时玩家还没绑定：入口消息 `scene_client_msg` 通过 `AllowUnboundTypes({MT_Scene_ClientMsg})`
  先按 `uid % N` 兜底落到某个 Worker；处理器算出场景 Owner，不是自己就 `Post` 过去。
  Owner 加入场景后在 `FreezeEntityRoutes()` 发布快照**之后**才回调 ack，避免绑定还没生效后续消息被丢。
- 绑定生效后，该玩家的场景动作/离开消息直接打到 Owner Worker；离开时 `SubmitUnbind` 生效后才回 ack；
  换场景是旧 Owner 先摘掉玩家，再让新 Owner 发起进场景并重绑。切图跨实例按约定走 NATS，不需要 scene 间建 TCP。
- **离线清理**：gateway 检测到断线（TCP 关闭 / 心跳超时 / idle 超时）后：
  - 同组 game 走 TCP 专线 `MT_Game_PlayerOffline`(29) 移出 `PlayerTable`（带 epoch，防顶号误删）；
  - scene 走 NATS 组广播 `gb.scene.<组>.broadcast.player.offline`（`MT_Scene_PlayerOffline`=30）。
  - scene 不参与分组（`-g` 只对 game/gateway 生效，scene 的组号为 -1），所以订阅用
    `ScenePlayerOfflineSubscribeSubject(group)`：有组号就精确订阅，没有（<=0）就通配订阅
    `gb.scene.*.broadcast.player.offline`。
  - 收到后按 `player_id` 找挂载该玩家的场景 Owner Worker，执行 `EvictPlayer` + `SubmitUnbind`；
    不在任何场景的直接忽略。相关指标：`gb_gateway_offline_notify_total{target,result}`、
    `gb_scene_offline_removed_total`、`gb_scene_offline_ignored_total`、`gb_game_player_offline_total{result}`。
  - 注意：NATS 分片订阅按 key 取模，不查实体路由表；以后 scene 若要从 NATS 收玩家消息，
    需要另加“按实体表找目标 Worker”的回调，或者让玩家消息继续只走 TCP。

**给新 C++ 服务接多 Worker 的顺序**：`OnServerInit()` 里按 `WorkerShardCount()` 建 `ShardSet<T>`
→ 覆写 `CreateWorkerLogic(shard_index, shard_count)` → `OnStartup()` 里注册 TCP 处理器（自动落到当前槽位）
或调 `RegisterShardSlot(..., CurrentWorkerIndex(), key_of, handler)`；有状态服务再在 `OnInit()` 里把 Router
设为 `Stateful`、登记兜底入口类型，并用 `SubmitBindSingle/SubmitUnbind` 维护归属。
改 `worker.<服务>` 不会热生效，要重启对应实例。

## 6. 广播的边界和坑

- **不保证送达**：Core NATS 是 at-most-once，实例当时离线或在重连就收不到。重要变更别只靠广播：
  启动时拉一次全量，广播只做增量通知；要可靠就上 JetStream。
- **广播别等回执**：`Request` 只等第一份回复。要收集多个实例的回执得自己做 scatter-gather。
- **防自激**：广播 handler 里不要再往同一个 subject 发；需要知道自己发的广播，就带 origin 实例号并跳过自己。
- **组归属启动时就定了**：组号来自进程启动参数 `-g <组号>`（默认 1），组内广播按这个组号订阅。
  改了 `-g` 要重启该实例才生效（启服面板只会自动重启组号/权重变了的那个实例）。
- **未分组服务收组广播**：scene 不参与分组（组号 -1），用通配订阅接所有组的离线通知，再靠本地状态判断
  是否真的托管该玩家，所以不会误删别的组的玩家。

## 7. 路由失效怎么兜底

- **登录链路（已实现）**：login 调 `gb.game.<组>.<实例>.player.login` 遇到 `503 No Responders` 或超时，
  会：① 调 `gb.player.route.del` 清掉旧路由（幂等，失败不阻断）② 调 `gb.player.route.pick`
  并带上 `exclude_game_instance=<刚失败的实例>` ③ 用新实例重试一次。没有别的可用实例就返回
  503 `no game available`，不会死循环。db 侧 `route.pick` 会忽略指向被排除实例的旧记录和候选。
- **gateway 转发链路**：只做同组校验；目标 game 不在本组链路表里就丢包记日志，不自动重选
  （换 game 要重新走登录加载玩家状态）。客户端重新登录会走上面的兜底自然恢复。

## 8. 新增服务 / 新增事件怎么加

1. 在 `res/config/config.yml` 的 `service_types` 和 `instances` 里加服务；需要通道的补 `message_routes`。
2. 无状态服务用 `QueueSubscribe(subject, QueueName("<svc>"), ...)`；
   有状态服务用 `InstancePrefix("<svc>", group, instance)` 拼自己的专属 subject。
3. 广播事件统一用 `BroadcastSubject` / `GroupBroadcastSubject` / `GroupAllBroadcastSubject`，别手写字符串。
4. 新的命名形态先改 `tests/fixtures/nats_subjects.yml`，让 C++ 和 Go 单测同时通过。

## 9. 相关文件与测试

- `src/misc/nats_subject.h/.cpp`、`tests/unit/nats_subject_test.cpp`
- `go_services/internal/common/msgids/nats_subject.go`、`nats_subject_test.go`
- 共享契约：`tests/fixtures/nats_subjects.yml`
- 多 Worker：`src/worker/sharding.h`、`src/network/manager/network_manager.cpp`、
  `src/middleware/nats/nats_manager.cpp`、`server/*/*_shard.h`、`tests/unit/sharding_test.cpp`
- scene 实体路由：`server/scene_server/scene_shard.*`、`scene_handlers.*`、`SceneWorkerLogic.*`、
  `tests/unit/scene_shard_test.cpp`
- 队列订阅集成测试：`tests/lua/integration/nats_test.lua`
- 路由兜底：`go_services/internal/modules/login/login.go`、`server/db_server/db_nats_handlers.cpp`、`res/proto/msg.proto`
