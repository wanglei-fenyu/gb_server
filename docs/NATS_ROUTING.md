# NATS 消息路由

这篇回答三个问题：**一条消息该发给谁、subject 怎么写、发不出去怎么兜底**。
C++、Go、Lua 三端按同一套规则拼 subject，共享测试契约在 `tests/fixtures/nats_subjects.yml`。

> **集群前缀（GB_CLUSTER）**：本文所有 subject / 队列组示例均为**逻辑名**（`message_ids.yml`、
> 业务代码、C++ `gb::nats` 构造器与 Go `msgids` 构造器都不带集群名）。实际 NATS wire 形态由
> 客户端层统一补齐：C++ `NatsManager`（`Publish/Reply/Subscribe/QueueSubscribe/AsyncRequest/
> RequestRaw/ActivateSharded`）与 Go `natsclient`（`Handle/Call/Publish`）把逻辑 subject 前置
> `<cluster>.`（`_INBOX` 与空串除外），队列组前置 `<cluster>-`。例如逻辑 `db.req` → wire
> `win_dev.db.req`；逻辑队列组 `db-svc` → wire `win_dev-db-svc`。`Parse` / `ParseSubject` 接收
> wire 形态：首段必须是合法集群名，从 `t[1]` 起按本文语法解析。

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
| 固定实例 | `<服务>.<组>.<实例>.<动作>` | `game.1.3.player.login` | 实例订阅自己的 |
| 任意实例 | `<服务>.<动作>` | `db.req` | 队列组 `<服务>-svc` |
| 定向实例 | `<服务>.<动作>.<实例号>` | `db.req.2` | 该实例普通订阅（不带队列组） |
| 全体某类服务 | `<服务>.broadcast.<主题>` | `game.broadcast.reload` | 各实例普通订阅 |
| 组内某类服务 | `<服务>.<组>.broadcast.<主题>` | `game.1.broadcast.evt` | 组内实例按自己的组号订阅 |
| 组内所有服务 | `group.<组>.broadcast.<主题>` | `group.1.broadcast.evt` | 组内 game + gateway 订阅 |

规则：

- `broadcast`、`group`、`all` 是保留词，不能当服务名，也不能出现在动作/主题里。
- 组号、实例号必须是正整数（定向实例号 1..100，与 `config.yml` 实例号范围一致）；
  动作/主题**任一段都不允许是纯数字**，否则会和组号、实例号段位混淆。
- 通配符 `*` 匹配一段、`>` 匹配剩余一段或多段（必须是最后一段），
  **只能用在订阅端**，发布永远发具体 subject。想收所有组的事件，订阅 `game.*.broadcast.evt`。
- 逻辑名统一以 `<服务>.` 或 `group.` 开头（不带历史 `gb.` 前缀与集群前缀），必须经 C++/Go 构造器生成或由 `message_ids.yml` 声明，
  并接受 `Parse` / `ParseSubject`（传入 wire 形态）校验；不再保留无前缀或旧服务名的历史主题。
- 同段位的多种消息编号共用一个 subject（如 db 的 11 个编号共用 `db.req`，mail/chat 分别用
  `mail.cmd.send` / `chat.cmd.message`），由 `meta.type` 在目标 Worker 内查回调，
  不按消息编号拆主题。
- 固定实例的前缀 `game.<组>.<实例>` 用 `InstancePrefix` 生成，后面再接 `.player.login` 这类动作。

### 2.1 定向到某个进程实例

`db.req` 这类任意实例主题靠队列组负载均衡，没法只发给某一个进程。定向通道在动作主题
**后面追加一段实例号**：`<服务>.<动作>.<实例号>`（1..100），例 `db.req.2`、
`mail.cmd.send.1`。构造器：C++ `nats::Instance(service, action, instance)`、
Go `msgids.InstanceSubject(service, action, instance)`；`Parse` / `ParseSubject` 识别为
`instance` 类型。

| 想要的效果 | 发布 subject | 订阅方式 |
|---|---|---|
| 任意一个 db 处理 | `db.req` | `db.req` + 队列组 `db-svc`（现状不变） |
| 只发给 db 实例 2 | `db.req.2` | 实例 2 订阅 `db.req.2`，**不带队列组** |
| 看某动作发给所有实例的消息 | —（发布不用） | `db.req.*`（`ActionSubscribe`），不带队列组 |
| 看 db 全部消息 | —（发布不用） | `db.>`（`AllSubscribe`），不带队列组 |

**为什么定向和任意不能共用一条通配队列订阅**：如果所有实例都
`QueueSubscribe("db.req.*", "db-svc")`，发 `db.req.2` 时队列组会随机挑一个成员，
定向就失效；若实例 2 再单独订阅 `db.req.2`，NATS 会同时给「队列组一份 + 专属订阅一份」，
db 写账号/路由，一条请求执行两次。NATS 没有订阅排除语法，所以两段地址空间必须不重叠：
任意层是 `db.req`（无实例号），定向层是 `db.req.<id>`。
`*` / `>` 只给订阅端用来收和观察，不参与业务负载均衡。

因为 `>` 只能是最后一段，「动作不定长 + 末尾实例号」没法用一条通配订阅一网打尽，
所以定向订阅直接用 `Instance` 生成的**精确 subject**（queue 传空串）。
旁听用 `ActionSubscribe` → `<svc>.<action>.*`（`*` 匹配末尾一段实例号）或
`AllSubscribe` → `<svc>.>`。

落地方式（现有发布方一行都不用改）：

- C++ db：`DbNatsHandlers::Register()` 把 11 个编号同时登记到 `db.req`（队列组 `db-svc`）
  和 `db.req.<InstanceId()>`（queue 传空串），两条都走 `RegisterShardTypeHandler` /
  `ActivateSharded`；消息到了由同一套 Router + `meta.type` 分发骨架处理，每个 db 进程多一条 NATS 订阅。
- Go mail/chat：同一个 dispatcher 再挂一次自己的定向 subject，`HandleDispatcher(directed, "", d)`。
- 新增服务照此办理：无状态服务用 `Instance("<svc>", "<action>", ServiceID)` 生成定向 subject，
  queue 传空串，别把定向层塞进队列组。

### 2.2 跨实例切图：定向通道的第一个业务接入

scene 之间不建 TCP 直连，跨实例切图走 NATS。这里的诉求恰好是「单独给某一个发」：
玩家从 scene 实例 A 的片切到实例 B 的片，只想让 A 解绑、B 接管，不能广播给所有 scene，
也不能让队列组挑一个来处理。所以切图走定向层 `scene.switch.<实例号>`。

| 项 | 取值 |
|---|---|
| 编号 | `MT_Scene_Switch = 31`（`message_ids.yml` 段 0 index 31，`TypeSceneSwitch`） |
| 基准 subject | `scene.switch`（清单里登记，供校验） |
| 实际发布 subject | `scene.switch.<id>`，由 `Instance("scene", "switch", id)` 生成 |
| 消息体 / 回包 | 复用 `SceneClientMessage` / `SceneReply`（不新增 proto） |
| 订阅方式 | 每个 scene 实例订阅自己那条，**不**带队列组 |

`op` 沿用 `scene_shard.h` 的定义：`0=enter`（迁入 `scene_id` 指定片）、
`1=leave`（移出当前片并解绑）。**一次跨实例切图 = 两条定向消息**：

```
给旧实例 A：-instance A -op leave  -slice <旧片ID>
给新实例 B：-instance B -op enter  -slice <新片ID>
```

发布方用 `go_services/cmd/scene_switch`（可复跑，非临时探针）：

```
go run ./cmd/scene_switch -instance 1 -player 1001 -slice 9001 -op leave
go run ./cmd/scene_switch -instance 2 -player 1001 -slice 9002 -op enter
```

消息到了 scene 实例后与客户端直连走同一套骨架：`RegisterShardTypeHandler` 登记编号，
入站由 Router 选 Worker（`MT_Scene_Switch` 与 `MT_Scene_ClientMsg` 一样登记在
`AllowUnboundTypes`，未绑定实体时按 uid hash 兜底），处理器再查 `SliceWorkerTable`
转到目标片 Owner Worker，执行状态变更 + `SubmitBindSingle` / `SubmitUnbind`，
**绑定生效后**才回 `SceneReply`，避免 ack 先于路由生效导致后续消息被丢。

两点边界：

- 定向请求没有客户端会话，`enter` 时 `SceneShard::Enter` 存的是空 session；玩家随后按
  game 下发的 `kcp_addr` 直连新实例，首包由 `SetSession` 补上下行连接。
- 旧实例的清理由发布方显式发 `leave`（本通道），不依赖广播或超时；这样一次切图
  只惊动两台被点名的实例。

## 3. 三端怎么写

| 能力 | C++（`NatsManager`） | Lua（`nats` 表） | Go（`natsclient`） |
|---|---|---|---|
| 广播订阅 | `Subscribe(subject, handler)` | `nats.Subscribe(subject, fn[, mode])` | `Handle(subject, "", h)` |
| 队列订阅 | `QueueSubscribe(subject, queue, handler)` | `nats.QueueSubscribe(subject, queue, fn[, mode])` | `Handle(subject, queue, h)` |
| 分片订阅（多 Worker，一个主题一个回调） | `RegisterShardSlot(subject, queue, worker_index, key_of, handler)` | `nats.SubscribeSharded(subject, queue, fn[, mode])` | 无（Go 单进程，靠多实例 + 队列组） |
| 分片订阅（多 Worker，一个主题多个编号） | `RegisterShardTypeHandler(subject, queue, worker_index, type, handler)` | `nats.SubscribeShardedType(subject, queue, msg_type, fn[, mode])` | `HandleDispatcher(subject, queue, d)`（`d.Register(type, h)`） |
| 发布 | `Publish(subject, meta, ...)` | `nats.Publish(subject, meta_bytes, ...)` | `Publish / PublishEvent` |
| 请求 | `Request<Proto>(...)` / `AsyncRequest` | `nats.AsyncRequest(...)` / `nats.Await` | `Call(...)` |

不管哪种订阅形态，**选线程只由 `Router::ResolveWorkerIndex(type, player_id)` 决定**：
Stateless 走 `ShardIndexOf(key, N)`（先 64 位混合再取模）、Stateful 查实体路由表、`player_id == 0` 落主线程、Stateful 未绑定直接丢。
进到目标 Worker 线程后再按 `meta.type` 查该槽位的回调表，和 TCP 的 `FindListenFunction` 同一套查法。

带类型的 `Subscribe<Proto>` / `QueueSubscribe<Proto>` 只是多了一步自动解码，规则一样。
subject 构造器在：

- C++：`cpp_services/contracts/nats_subject.h/.cpp`（命名空间 `gb::nats`）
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
- **TCP 和 NATS 用同一个决策者**：都是 `Router::ResolveWorkerIndex(type, player_id)`，
  Stateless 下等价于 `ShardIndexOf(key, N)`（64 位 SplitMix64 混合后取模，Worker 下标 `shard + 1`），
  Stateful 下查实体路由表。同一个玩家无论从 TCP 来还是 NATS 来，都落在同一个 Worker 上。
- **处理器表按槽位分**：`NetworkManager` 每个槽位一份 Listen/RPC 表；NATS 分片订阅
  （`NatsShardHandlerTable`）同样是每个槽位一份「编号 → 回调」表，加一个默认回调位。
  注册时按当前线程所属 Worker 归位，查找时先查目标槽位，没有就回退槽位 0
  （兼容全局处理器和单测），但**投递线程不变**。

NATS 订阅不是每个 Worker 各建一条。各 Worker 在启动时调 `RegisterShardSlot`（或按编号调
`RegisterShardTypeHandler`）只**登记**自己槽位的 handler，`ServerApp::OnStartup()` 等登记完后
调一次 `ActivateSharded()`，对每个 `(queue, subject)` 只建**一条**订阅。
消息到了以后：拆 30 字节 Meta → Router 选目标 Worker → `PostToWorker` → 在目标线程里
按 `meta.type` 二次分发到真正的回调。细节兜底：

- `meta.user_unique_id` 缺失（老消息）→ 用主题登记的 `key_of` 从 body 补齐身份，**只补身份不参与选线程**；
- `key_of` 抛异常 / 补不到 → 按系统消息落主线程；
- Router 判定丢弃（Stateful 未绑定实体）→ 直接丢并计数，**不回退主线程**，
  不再有「先投错线程再查实体表转发」的补丁逻辑；
- 目标槽位没登记回调 → 按槽位 0 的全局表兜底，但仍在目标 Worker 线程执行；
- 没有普通 Worker（Lua 单测）→ 固定槽位 0，登记即生效；
- 同一 Worker 重复登记同一个 `(queue, subject)` → 替换默认回调；同编号重复登记 → 后者覆盖前者，不多建订阅；
- `queue` 传空串 → 不进队列组，但同进程仍只有一条订阅。

**请求 / 回复边界**：入站 `Msg` 和 `Request` 都走 Router + 按 type 查回调；`Response` 是请求-回复链路的
回包，发到一次性 inbox 由 `OnNatsInboxMsg` 直接唤醒发起方（Go 侧由 `RequestMsgWithContext` 收），
不进 type 表。C++ 的 `ReplyMeta` / Go 的 `protocol.ReplyMeta` 都沿用请求的 `type` 和 `sequence`。

各服务当前的分片范围：

| 服务 | 每片一份的状态 | 全进程共享 | NATS 订阅与 key |
|---|---|---|---|
| gateway | `SessionTable` / `PendingReplyTable` / `GatewayHandlers` | `ForwardRouter`、`GameLinkManager`（链路表由 etcd `/<cluster>/groups/<group>/game/` 发现维护）、`GameDiscovery` | 不订阅 NATS；TCP 处理器校验 `meta.user_unique_id == msg.player_id()`，不一致丢弃 |
| game | `PlayerTable` / `GateSelector` / `GameLoginService` / `GameNatsHandlers` / `GameTcpHandlers` | 路由/配置等只读依赖、`ServiceDirectory`（同组 gateway 目录，登录时实时读） | `game.<组>.<实例>.player.login`（不进队列组）；key 取 `PlayerLoginReq.player_id`，解析不到用 `meta.user_unique_id` |
| db | `RouteTable`（内部加锁，防异步回调与 Worker 并发） | `AuthService`、`RouteStore`、`SceneStore`（Redis `<cluster>:slices` 片归属 + `<cluster>:player_scene:<id>` 玩家场景位置）、`PlayerPicker`、运行时配置、`ServiceDirectory`（etcd 中全部服务实例目录：route.pick 读 game，HTTP 登录/会话校验读 gateway） | 单一 `db.req` + 队列组 `db-svc`，按 `meta.type` 分发 11 个编号（注册/登录/加载/route.* / slice.resolve / scene.presence.*）；key 取请求体 `player_id`（slice.resolve 取 `slice_id`）；register/login 只有 username，按 username 稳定 hash（`PlayerPicker::Hash`）选片（认证无分片状态），load / route.* 按雪花 `player_id` 选片 |
| scene | `SceneShard`（按场景 Owner 分片，同场景玩家在同一线程） | `SceneHandlers` 只持引用；广播只在本 Worker 内遍历 | 玩家消息走 TCP；离线通知见下 |

两个硬约束：

- 负载上报只报一次：game 的 etcd 负载上报只在 shard 0 的 `OnTick` 里做，取数时汇总所有分片的玩家数。
- `meta.user_unique_id` 和消息体里的 `player_id` 必须一致：gateway / game 的 TCP 入口会校验，
  不一致直接丢弃并计数，避免用路由键分片后操作到另一个玩家的数据。

**有状态服务（scene）不按 uid 取模，按实体路由表找 Worker：**

- scene 的 Router 是 `Stateful`，`entity_route_table_` 存 `player_id -> 片 Owner Worker`。
- 两级选址别混：**片 → scene 实例**由 Redis hash `<cluster>:slices` 决定（db 的 `scene_store.*` 代理读写，game 进场景时经 `db.req` 现查、不缓存不订 pub/sub），**片 → Worker**由 `SliceWorkerTable`（`slice_id -> worker_index`，scene 进程级全局映射表）决定：
  首次进入按 `Pick` 的选址策略确定性登记，之后一律查表，不按 `scene_id % N` 隐式取模。
  一个 Worker 可托管多张片，同片所有玩家都在同一线程里，片内交互不用加锁。
  替换选址策略只改 `SliceWorkerTable::Pick`，`SceneShard` 不含选址公式。
- 进场景时玩家还没绑定：入口消息 `scene_client_msg` 通过 `AllowUnboundTypes({MT_Scene_ClientMsg})`
  先按 `uid` 的混合哈希（`ShardIndexOf`）兜底落到某个 Worker；处理器查 `SliceWorkerTable` 得到片 Owner，
  不是自己就 `Post` 过去（跨 Worker 转发由 `gb_scene_enter_forward_total` 计数）。
  Owner 加入场景后在 `FreezeEntityRoutes()` 发布快照**之后**才回调 ack，避免绑定还没生效后续消息被丢。
- 绑定生效后，该玩家的场景动作/离开消息直接打到 Owner Worker；离开时 `SubmitUnbind` 生效后才回 ack；
  换场景是旧 Owner 先摘掉玩家，再让新 Owner 发起进场景并重绑。切图跨实例按约定走 NATS，不需要 scene 间建 TCP。
- **离线清理**：gateway 检测到断线（TCP 关闭 / 心跳超时 / idle 超时）后：
  - 同组 game 走 TCP 专线 `MT_Game_PlayerOffline`(29) 移出 `PlayerTable`（带 epoch，防顶号误删）；
  - scene 走 NATS 组广播 `scene.<组>.broadcast.player.offline`（`MT_Scene_PlayerOffline`=30）。
  - scene 不参与分组（`-g` 只对 game/gateway 生效，scene 的组号为 -1），所以订阅用
    `ScenePlayerOfflineSubscribeSubject(group)`：有组号就精确订阅，没有（<=0）就通配订阅
    `scene.*.broadcast.player.offline`。
  - 收到后 Router 按实体路由表把消息直接投到挂载该玩家的场景 Owner Worker，
    执行 `EvictPlayer` + `SubmitUnbind`；不在任何场景的直接忽略并计数。相关指标：
    `gb_gateway_offline_notify_total{target,result}`、`gb_scene_offline_removed_total`、
    `gb_scene_offline_ignored_total`、`gb_game_player_offline_total{result}`。
  - 玩家未绑定实体时 Router 在入口就丢消息（`MT_Scene_PlayerOffline`=30 不在
    `AllowUnboundTypes` 里），不会再进 handler；语义与原来的「忽略」等价，但
    `gb_scene_offline_ignored_total` 与 id/group 校验不再执行。
  - **场景直连自身心跳**：scene 的 KCP 连接上客户端发 `MT_Heartbeat_Ping`(10)、scene 回
    `MT_Heartbeat_Pong`(11) 并刷新场景内玩家活跃；`SceneHandlers::Maintain` 每秒按
    `heartbeat.client` 判定心跳漏报/idle 超时，超时玩家退片 + `SubmitUnbind` + 发场景位置删除
    + 关闭 KCP 会话（`gb_scene_ping_total`、`gb_scene_heartbeat_timeout_total{reason}`）。
    这样 gateway 仍在线但 scene UDP 通道静默中断时，scene 也能在超时后回收连接。
  - scene 现在可以放心从 NATS 收玩家消息：选线程统一走 Router 的实体表，
    不再受「按 key 哈希分片」限制，也不需要另加转发回调。

**给新 C++ 服务接多 Worker 的顺序**：`OnServerInit()` 里按 `WorkerShardCount()` 建 `ShardSet<T>`
→ 覆写 `CreateWorkerLogic(shard_index, shard_count)` → `OnStartup()` 里注册 TCP 处理器（自动落到当前槽位），
或调 `RegisterShardSlot(..., CurrentWorkerIndex(), key_of, handler)`（一个主题一个回调）／
`RegisterShardTypeHandler(..., CurrentWorkerIndex(), type, handler)`（一个主题多个编号）；
有状态服务再在 `OnInit()` 里把 Router 设为 `Stateful`、登记兜底入口类型，并用
`SubmitBindSingle/SubmitUnbind` 维护归属。改 `worker.<服务>` 不会热生效，要重启对应实例。

实现见 `cpp_services/component/middleware/nats/nats_shard_dispatch.h/.cpp`（分发骨架，可单测）与
`cpp_services/component/middleware/nats/nats_manager*.cpp`（nats.c 接线）。单测：`tests/unit/middleware/nats_shard_dispatch_test.cpp`。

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

- **登录链路（已实现）**：login 调 `game.<组>.<实例>.player.login` 遇到 `503 No Responders` 或超时，
  会：① 调 `db.req`（`MT_Route_Del`=26）清掉旧路由（幂等，失败不阻断）② 调 `db.req`（`MT_Route_Pick`=23）
  并带上 `exclude_game_instance=<刚失败的实例>` ③ 用新实例重试一次。没有别的可用实例就返回
  503 `no game available`，不会死循环。db 侧 `route.pick` 会忽略指向被排除实例的旧记录和候选。
- **gateway 转发链路**：只做同组校验；目标 game 不在本组链路表里就丢包记日志，不自动重选
  （换 game 要重新走登录加载玩家状态）。客户端重新登录会走上面的兜底自然恢复。

## 8. 新增服务 / 新增事件怎么加

1. 在 `resource/config/config.yml` 的 `service_types` 和 `instances` 里加服务；消息编号与段位路由统一在
   `message_ids.yml` 登记（不再有 `message_routes` 第二份表）。
2. 无状态服务用 `QueueSubscribe(subject, QueueName("<svc>"), ...)`；
   有状态服务用 `InstancePrefix("<svc>", group, instance)` 拼自己的专属 subject。
3. 广播事件统一用 `BroadcastSubject` / `GroupBroadcastSubject` / `GroupAllBroadcastSubject`，别手写字符串。
4. 新的命名形态先改 `tests/fixtures/nats_subjects.yml`，让 C++ 和 Go 单测同时通过。

### 新增一条消息要改哪几个文件（已有段位内）

1. `resource/config/message_ids.yml` 加一行：`segment + index + name + proto + transport + app [+ subject/group_scoped]`。
   这一行同时也是路由规则：`app` 名必须在 `config.yml` 的 `service_types` 里（由它反查 APP_TYPE 数字），
   且与**同段位其它条目**的 `transport / app / subject / group_scoped` 完全一致；启动自校验会检查。
2. 在 `resource/proto/<domain>/*.proto` 加消息体（按功能域归属，见 `resource/proto/README.md`），重新生成 protobuf。
3. 业务侧注册回调：
   - C++ TCP：`NetworkManager::Listen(type, ...)`；
   - C++ NATS 分片：`RegisterShardTypeHandler(subject, queue, 当前槽位, type, handler)`，
     或老接口 `RegisterShardSlot`（一个主题一个回调）；
   - Go NATS：`Dispatcher.Register(type, handler)`（一个主题多个编号）；
   - Go HTTP：按路径注册 handler，调用 `Call` 时带上 `msgids.TypeXxx`，不要传 0。
4. 对应的 C++ / Go 常量表若由清单生成则不用手改；当前仍需同步
   `cpp_services/contracts/message_type.h` 与 `go_services/internal/common/msgids/msgids.go`。

`message_ids.yml` 是编号与段位路由的唯一事实源：`message_stride` 只在它一份，
`virtual_nodes` 只在 `config.yml` 一份（一致性 hash 的静态精度系数，不随 etcd 在线实例变化）。
网关按 `type` 查清单转发，**加消息不加主题、不加订阅**——同段位共用同一 subject，主题数按投递形态收敛。

## 9. 相关文件与测试

- `cpp_services/contracts/nats_subject.h/.cpp`、`tests/unit/middleware/nats_subject_test.cpp`
- `go_services/internal/common/msgids/nats_subject.go`、`nats_subject_test.go`
- 共享契约：`tests/fixtures/nats_subjects.yml`（`subjects` / `queues` / `subscribes` / `invalid` 四段，订阅端通配形态也在其中）
- 多 Worker：`cpp_services/runtime/worker/sharding.h`、`cpp_services/runtime/router/router.*`、`cpp_services/runtime/network/network-manager.cpp`、
  `cpp_services/component/middleware/nats/nats_manager*.cpp`、`cpp_services/component/middleware/nats/nats_shard_dispatch.*`、
  `go_services/internal/common/natsclient/dispatcher.go`、`server/*/*_shard.h`、
  `tests/unit/worker/sharding_test.cpp`、`tests/unit/middleware/nats_shard_dispatch_test.cpp`、
  `go_services/internal/common/natsclient/dispatcher_test.go`
- scene 实体路由：`cpp_services/server/scene/core/scene/scene.*`、`cpp_services/server/scene/app/handlers/handlers.*`、
  `cpp_services/server/scene/app/application/application-worker_logic.*`、`tests/unit/server/scene_shard_test.cpp`
- 队列订阅集成测试：`tests/lua/integration/nats_test.lua`
- 路由兜底：`go_services/internal/modules/login/login.go`、`cpp_services/server/db/app/nats_handlers/nats_handlers.cpp`、`resource/proto/<domain>/*.proto`
