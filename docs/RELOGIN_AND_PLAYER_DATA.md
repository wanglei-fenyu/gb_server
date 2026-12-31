# 重新登录（顶号）、Proto 拆分与玩家数据存储设计

> 本文件记录本轮实现的设计取舍与已知边界，配合代码一起阅读。
> 流程图（注册 / 登录 / 首包绑定 / 重登）见 [`docs/FLOWCHARTS.md`](FLOWCHARTS.md)。
> 相关代码：`cpp_services/server/db/{core/auth_service,app/nats_handlers,app/application}`、
> `cpp_services/server/game/{app/tcp_handlers,core/data}`、`cpp_services/server/gateway/{core/session,app/handlers,app/worker_logic}`、
> `go_services/internal/modules/login`、`resource/proto/`。

## 1. 重新登录（顶号）做对了什么

旧问题（已在上一轮修复，本轮保留并补 E2E）：

| 问题 | 处理 |
|---|---|
| 粘性重登复用旧 epoch：旧连接关闭产生的 `player.offline` 会按 epoch 删除**新**会话；旧连接迟到的 `route.del` 会删新路由 | `route.pick` 粘性分支也调用 `NextEpoch`，每次登录都有新 epoch；旧连接的离线通知/route.del 因 epoch 不匹配被忽略 |
| 登录中途失败（game 不可用/加载失败）已把旧会话在 Redis 里作废 | `AuthLogin` 只验密 + 发 token，不再写 session；整条链路成功后再调 `SessionActivate`（校验 route epoch 后原子写 `session:<hash>` + `session_user:<username>`）；失败按 epoch 条件回滚路由，旧会话/旧路由保持不变 |
| 顶号后旧连接仍可发 Mail/Chat（网关原始中转只看绑定，不校验 token） | 网关绑定新会话时立即关闭旧会话并清除旧 pending；另有周期复核（默认 20s，`HeartbeatPolicy::verify_interval_sec`），发现会话失效就关闭旧连接 |
| pending 回包串号 / 新请求序号被旧等待项挡住 | `PendingReplyTable` 禁止不同会话覆盖同一 `(player_id, sequence)`；顶号/会话关闭时 `PurgeBySession` 清理旧会话未回包项 |
| 旧连接不收到“被顶”反馈 | 旧连接关闭（打日志/指标）；客户端侧可基于断线重连。推送式 `KickNotify` 尚未实现，列在后续项 |

**时序（简化）**

```
client → login: POST /api/login
login → db: AuthLogin(username,password)        # 只验密+发 token，不写 session
login → db: RoutePick(player_id)                # 粘性选 game；epoch 必须新建
login → game: PlayerLogin(token, epoch, gate)   # game 更新 PlayerTable
login → db: SessionActivate(username, player_id, epoch, token, gate)  # 校验 route.epoch 后原子写 session
login → client: {gateway, token, epoch, ...}
  失败：login → db: RouteDel(player_id, epoch) # 仅删本次 epoch 的路由，旧会话不受影响
```

**网关首包绑定**仍会向 db `SessionVerify` 校验 token 对应的会话；新连接绑定成功 → 旧连接被关闭；
game 的四个业务入口（ClientMessage/EnterScene/PlayerDataGet/Set）仍逐条校验 `player->token == msg.token()`，
所以旧连接即使尚未被网关关闭，业务消息也会被 game 拒绝（`token_mismatch`）。

**E2E 工具**：`go_services/cmd/relogintest`（`make -C go_services build-relogintest`）

```bash
./bin/relogintest -login http://127.0.0.1:18500 -u relogin_e2e_0001 -p relogin_pass_123
```

覆盖：第一次登录+echo → 二次登录 token/epoch 变化 → 新会话 ping/echo → 旧 token 业务消息无 echo →
等待旧会话被关闭（顶号或 20s 复核）→ 旧会话关闭后新会话仍 ping/echo 正常（验证旧离线通知不误删新会话）。

## 2. Proto 为什么按功能域分目录

详见 [`docs/PROTO_GUIDE.md`](PROTO_GUIDE.md) 与 [`resource/proto/README.md`](../resource/proto/README.md)。
结论：按功能域（auth/session/route/player/game/scene/sidecar/common）拆；不按“发送方/接收方”拆——
同一消息常被多段链路复用，按端点归属会反复搬家。一个域内请求/响应/通知放在一起；消息编号仍在
`resource/config/message_ids.yml`。C++ 生成物按域进子目录（`#include "player/player_data.pb.h"`），
Go 仍生成到单一 `msgpb` 包（文件名取 proto 基名，全局唯一）。

## 3. 玩家数据：glaze + Mongo

### 3.1 结构体与序列化

```cpp
struct PlayerData {
    int     level{1};
    int64_t exp{0};
    // 新字段直接加；字段名即 Mongo 文档字段名
};
```

- **编解码走 glaze**：`glz::write_bson` / `glz::read_bson`（`<glaze/bson.hpp>`）。
  读取关闭 `error_on_unknown_keys`，所以文档里的 `player_id/created_at/updated_at/_id` 或未来版本
  新增字段不会导致解析失败；缺失字段保留结构体默认值。
- 读出后仍调用 `ValidatePlayerData` 校验范围：损坏值（如 level=0）返回错误，**绝不回落默认值覆盖存档**。
- 存储层字段 `player_id`（十进制字符串，唯一索引 `uniq_player_id`）、`created_at`、`updated_at`
  由 `MongoPlayerDataStore` 维护，不进 `PlayerData` 结构体。
- 兼容旧的平铺文档（`level`/`exp` 顶层字段）；现有 MySQL/PG 无关。

### 3.2 “有变化才存、只存变化部分”怎么实现

`PlayerDataState` 保存两份值：`current_`（业务可改）与 `baseline_`（上次成功落库的快照）。

1. 业务修改直接改 `current_`（`state.Mutable()`）；`Dirty()` 通过字段比较得出，无需手工置脏标记。
2. 落库调用 `SavePatch(player_id, current, baseline, force)`：
   - 先做**字段级 diff**（glaze 反射遍历字段）：完全一致 → 直接返回 `changed=false`，**不访问 Mongo**；
   - 有变化 → 构造 `$set` 子文档，**只包含变化字段**（例：只改 exp → `{"exp": 9999, "updated_at": ...}`），
     `$setOnInsert: {player_id, created_at}` 保证首次插入；`AsyncUpsert` 原子执行；
   - `force=true` 用于“存档文档尚不存在”的首次写入：即使值等于默认值也落库，保证文档存在。
3. 成功后调用方 `Commit()`（`baseline_ = current_`）；失败时内存态/基线都不变，响应错误，可重试。

嵌套结构体递归展开为点号路径（`"bag.gold"`），未变化的兄弟字段不写；**容器（vector/map）暂不支持增量**
（编译期 `static_assert` 提示），需要时扩展 `AppendLeaf/DiffAggregate` 并设计整体替换语义。

### 3.3 game 侧内存态与生命周期

`GameTcpHandlers`（每分片一个对象，单 Worker 线程访问，无锁）持有
`unordered_map<player_id, PlayerDataEntry{ PlayerDataState state; uint64_t epoch; bool exists; }>`：

- **Get**：命中内存直接回包，不再打 Mongo；未命中先 `Load`（按 player_id 路由到固定分片，回调 post 回本 Worker）。
  文档不存在 → 默认值内存态 `exists=false`。
- **Set**：先确保内存态已载入 → 得到新值 → `SavePatch(pid, next, baseline, force=!exists)`：
  - 与基线相同 → 无 Mongo 访问，响应成功（指标 `unchanged`）；
  - 变化 → 只 `$set` 变化字段，成功后更新内存态并 `Commit`，`exists=true`。
- **epoch 绑定**：entry 记录加载时的玩家会话 epoch；若玩家顶号/换 game 后回来，epoch 不匹配会自动重读存档，
  避免继续使用过期内存态。`OnPlayerOffline`（Removed/StaleEpoch）释放内存态。
- **延迟加载**：当前在第一次 Get/Set 时才载入（不是登录时）。这样登录路径不受 Mongo 抖动影响；
  后续可把“登录时预加载”接在 `GameLoginService` 完成前（需要给登录增加失败语义与测试）。

### 3.4 后续项（未在本轮做）

- 登录时预加载 / 登录失败拒绝（现在首次数据访问才加载）。
- 非消息驱动的修改（战斗、定时发奖等）→ `Mutable()` 后由定时器 `FlushDirty` 批量刷盘；
  当前只有 PlayerDataSet 写回，已立即持久化。
- 多写者/乐观锁：现在依赖 route+epoch 保证同一玩家只在一个 game 实例被处理；若要支持跨实例写或回滚，
  在文档加 `rev` 字段并用 `{player_id, rev}` 条件更新 + `$inc rev`。
- 容器字段增量、跨集合拆分（大背包单独集合）。
- `Timeout`/内存压力下的淘汰策略（当前仅离线/代次变化时释放）。

## 4. 测试与回归

- 单测：`tests/unit/server/player_data_test.cpp`（glaze BSON 往返、未知字段兼容、损坏存档拒绝、
  diff-only 与无变化为空、内存态 Dirty/Commit、无变化 SavePatch 不触碰 Mongo）；
  网关 `pending purge`/周期复核/`Add` 语义在 `tests/unit/server/gateway_module_test.cpp`。
- 工具：`cmd/relogintest` 覆盖顶号全链路；`cmd/relaytest`、robot 场景与既有单测回归。
- 步骤：本地/186 `cmake --build … --target gb_tests` → `gb_tests.exe "[unit]"`；
  `go test ./internal/...`；186 上 `quick_start.py` 重启后跑 `relogintest`、`relaytest`、robot。
