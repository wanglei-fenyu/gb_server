# 中间件模块（middleware）

一句话：**服务器连外部存储和消息总线的地方**——Redis、PostgreSQL、MongoDB、NATS、ETCD 五种客户端，
每种都有「C++ 实现」和「Lua 绑定」两层。业务代码和 Lua 脚本不直接碰第三方库，统一用这里的接口。

## 目录速览

每个中间件是一个独立模块（`gb.middleware.<name>`）并独占一个目录：主接口 `<name>.cppm`、
分片 `<name>-<分片>.cppm`、实现单元 `<name>-<分片>[-<描述>].cpp` 全部扁平放在该目录下；
主接口只做聚合，外部统一 `import gb.middleware.<name>;`。
Lua 绑定（`register_*` 与回调桥）在 `cpp_services/assembly/middleware/`（模块 `gb.assembly.middleware`，主接口 `assembly_middleware.cppm` 在模块根，分片 `redis` / `postgres` / `mongodb` / `nats_etcd` 各自放在同名子目录）。

| 目录 | 模块 | 分片（`<name>-<分片>.cppm`） | 做什么 |
|---|---|---|---|
| `redis/` | `gb.middleware.redis` | `config` / `value` / `connection` / `pool` / `slice` / `runtime` | Redis 连接池/重连、值树与片归属契约（纯逻辑） |
| `postgres/` | `gb.middleware.postgres` | `config` / `value` / `result` / `connection` / `pool` / `pg_connection` / `pg_group` | PostgreSQL 值模型/结果集、连接与连接组、自动重连 |
| `mongodb/` | `gb.middleware.mongodb` | `config` / `types` / `manager` | MongoDB 配置、错误/选项类型、专用 op 线程池与 `MongoManager` |
| `nats/` | `gb.middleware.nats` | `types` / `manager` / `dispatch` / `internal` | NATS 发布/订阅/请求应答、分片订阅分发与内部载荷辅助 |
| `etcd/` | `gb.middleware.etcd` | `manager` / `detail` / `registry` / `directory` | 服务注册与发现（lease、组/权重/负载）、服务目录快照 |

大文件按职责拆成多个 `.cpp`（同一类/同一注册入口的实现分文件）；CMake 用
`GLOB_RECURSE CONFIGURE_DEPENDS` 自动收集新增实现与分片文件，无需改 CMakeLists。

Lua 侧的接口大致是 `redis.Connect/Set/AsyncCall`、`pg.AsyncConnect/AsyncQuery`、
`mongo.Connect/AsyncFindOne/AsyncUpdateOne`、`nats.Connect/Publish/Subscribe`、`etcd.Connect/Put`，
完整列表看各 `register_*.cpp`。

## Redis 直连读写（所有 C++ 服务 + Lua 共用）

- **谁都能直接读写**：`db` / `game` / `scene` / `gateway` 启动时由 `gb.assembly` 统一按 `config.yml` 的 `redis:` 段
  初始化进程级连接池 `gb::RedisRuntime::Instance()`，不需要各自再初始化；配置非法时只告警并保持未初始化
  （`GetConnection()` 返回 `nullptr`），但 `db` 依赖 Redis，会在自己的启动阶段检查并失败。
- **C++ 用法**（在 Handler / Worker 线程里）：

  ```cpp
  import gb.middleware.redis;

  auto& rt = gb::RedisRuntime::Instance();
  if (!rt.IsInitialized())
  {
      // 无 Redis 能力：按“缓存依赖不可用”处理（不要当成 key 不存在）
  }
  RedisConnection* conn = rt.GetConnection();   // round-robin；暂无健康连接时为 nullptr
  if (!conn)
      return;                                    // 连接池正在重连
  conn->AsyncGet(key, [](RedisError err, std::string value) {
      // 回调在共享 IO 线程；要访问 Worker 线程状态请 Post 回去
  });
  ```

  连接对象提供 `AsyncGet / AsyncSet / AsyncSetEx / AsyncSetNx / AsyncDel / AsyncEval / AsyncHGet / ...`
  （见 `redis-connection.cppm`）；值类型与 Lua 的 `redis.*` 一致。`GetConnection()` 返回的是池内连接，
  不要缓存/长期持有；需要池本身（例如把 Redis 注入已有组件）用 `rt.Pool()`。
- **Lua 用法**：服务进程里 `redis.Get/Set/AsyncGet/...` 自动走同一个 `RedisRuntime` 连接池，
  **脚本无需再调用 `redis.Connect`**；`redis.IsHealthy()` 也看运行时池。没有 ServerApp 的单测/独立脚本
  仍保留原行为（`redis.Connect` 建 Lua 自己的池）。
- **生命周期**：启动在 `DefaultServerAssembly::OnServicesReady`（NATS 之后、etcd 之前）；停止在
  `OnStopEndpoints` 里 `RedisRuntime::Instance().Close()`，早于 IO 线程停止。db 的
  `AuthService / RouteStore / SceneStore` 现在复用同一个 `RedisRuntime` 池，不再自建池。
- **线程约定**：Redis 异步回调运行在共享 IO 线程，与 `MongoManager` 相同；需要改 Worker 本地状态时
  `Worker::Post` 回来。连接池自动重连，启动阶段异步建连，不必在启动时等 Redis ready。

## 0. MongoDB 用法（活动/玩法/存档数据直连）

- **定位**：账号、订单等核心交易数据仍走 PostgreSQL；活动/玩法/游戏存档等业务数据放 MongoDB，
  `game` 等服务通过 `mongo.*` 直连（`mongodb:` 配置段，`host` 留空 = 不连接）。
- **线程模型**：`mongocxx` 是同步 API。`MongoManager` 持有共享 `mongocxx::pool` 与独立的
  `Asio::thread_pool`（`op_threads`，默认 2）；阻塞驱动调用都在 op 线程执行，不占 Worker 帧循环。
  **回调在 op 线程执行**，Lua 绑定层通过 `Worker::Post` 投回发起 Worker 后再调用 Lua 回调；
  C++ 业务使用回调时也要自行投回目标 Worker。未初始化时异步调用立即回调 `MongoError::NotInitialized`；
  op 队列满（`queue_capacity`）立即回调 `QueueFull`，不阻塞调用方。
- **多库与库名**：配置里**不写库名和集合名**（`mongodb:` 只有连接参数）。MongoDB 一个连接池
  天然可访问任意 database，库名由业务每次调用时传入、集合名是每次操作参数：
  `mongo.Use("activity")` 设置**当前 Worker 的默认库**（存在该 Worker 自己的 Lua 状态里，
  不同 Worker 互不影响）；`mongo.Database()` 读当前库；`mongo.Db("activity")` 返回绑定该库的句柄表
  （`h:AsyncFind(...)` / `h:Await("Find", ...)`，不受 `mongo.Use` 影响，适合并发协程）。
  未设置库且未用句柄时异步调用立即回调 `"database not set"` 错误；库名/集合名会校验合法性
  （库名 ≤63 字节且不含 `/\. "$*<>:|?`，集合名不含 `$`、不以 `system.` 开头），非法立即回调错误。
  C++ 侧 `MongoManager` 每个 `Async*` / `Co*` / `Sync*` 操作第一个参数就是 `db`（显式传入，无默认库）。
  能力集合（`Async*` / `Sync*` / `Co*` 三套基本对齐）：
  - 增删改查：`Ping / InsertOne / InsertMany(ordered) / FindOne / Find / Count / UpdateOne /
    UpdateMany / UpdateOnePipeline / UpdateManyPipeline / ReplaceOne / Upsert / DeleteOne /
    DeleteMany / BulkWrite(ops, ordered)`
  - 原子读改：`FindOneAndUpdate / FindOneAndUpdatePipeline / FindOneAndReplace / FindOneAndDelete`
    （选项 `{ return_after, upsert, sort, projection }`，返回改前/改后文档或 `nullopt`）
  - 聚合：`Aggregate(pipeline, { allow_disk_use, batch_size })`
  - 索引与集合：`CreateIndex(keys, { name, unique, sparse }) / CreateIndexes / DropIndex(name) /
    ListIndexes / DropCollection`
  - 原生逃生口：`RunCommand(command)` 可执行任意数据库命令（含聚合/管理类命令）
  多文档更新/删除返回 `matched/modified` / `deleted`，`InsertMany` 返回 `inserted` 与各文档 `_id` 文本。
  `BulkWrite` 单条操作为 `MongoBulkOp{kind, doc, filter, update, pipeline, upsert}`（`kind` 取
  `InsertOne / UpdateOne / UpdateMany / ReplaceOne / DeleteOne / DeleteMany`，`update` 与 `pipeline`
  二选一），返回聚合计数 `{inserted, matched, modified, deleted, upserted}`；`ordered=false` 时遇错继续。
  `CoPing / CoInsertMany / CoFindOne / CoFind / CoAggregate / CoCount / CoUpdateOne / CoUpdateMany /
  CoUpdateOnePipeline / CoUpdateManyPipeline / CoReplaceOne / CoUpsert / CoDeleteOne / CoDeleteMany /
  CoRunCommand / CoCreateIndex / CoCreateIndexes / CoDropIndex / CoListIndexes / CoDropCollection /
  CoBulkWrite / CoFindOneAndUpdate / CoFindOneAndUpdatePipeline / CoFindOneAndReplace / CoFindOneAndDelete`
  用 `co_await` 直接拿 `{MongoStatus, 结果}`。
  同步阻塞接口（`Sync*`）直接在调用线程取池连接执行（不经 op 线程池、不受 `queue_capacity` 限制，
  并发上限受 `pool_size` 约束），**仅限离线工具 / 启动脚本 / 单测等非 Worker 线程**，
  禁止在 Worker 帧循环、Lua 协程或 op 线程回调中调用。
  账号需在目标库上有权限（`root` 或 `readWriteAnyDatabase` 可访问任意库）。
- **Lua 约定**：`callback(err, result)`，`err=""` 成功，回调在发起 Worker 线程执行；
  `mongo.Await(method, ...)` / `h.Await(method, ...)` 为纯 Lua 协程包装（与 `redis.Await` / `pg.Await` 同构）。
  已注册：`Connect / IsConnected / Use / Database / Db / AsyncPing / AsyncInsertOne / AsyncInsertMany /
  AsyncFindOne / AsyncFind / AsyncAggregate / AsyncCount / AsyncUpdateOne / AsyncUpdateMany /
  AsyncReplaceOne / AsyncUpsert / AsyncDeleteOne / AsyncDeleteMany / AsyncRunCommand /
  AsyncCreateIndex / AsyncCreateIndexes / AsyncDropIndex / AsyncListIndexes / AsyncDropCollection /
  AsyncBulkWrite / AsyncFindOneAndUpdate / AsyncFindOneAndReplace / AsyncFindOneAndDelete / Await`，
  并按异步方法自动生成 `SyncPing / SyncInsertOne / SyncInsertMany / SyncAggregate / ... /
  SyncCreateIndex / SyncDropIndex / SyncListIndexes / SyncDropCollection / SyncBulkWrite /
  SyncFindOneAndUpdate / SyncFindOneAndReplace / SyncFindOneAndDelete` 语法糖；句柄支持 `h:Sync<Name>`。
  `AsyncUpdateOne` / `AsyncUpdateMany` 的 `update` 参数自动识别：文档形态（`{ ["$set"] = {...} }`）走普通更新，
  数组形态（`{ { ["$set"] = {...} } }`）走 pipeline 更新；`AsyncAggregate(coll, pipeline, [opts], cb)`
  的 pipeline 为阶段数组；`AsyncCreateIndex(coll, keys, { name, unique, sparse }, cb)` /
  `AsyncCreateIndexes(coll, { { keys = ..., name = ..., unique = ... }, ... }, cb)`；
  索引/集合管理回调签名为 `callback(err, ok)`，`AsyncListIndexes` 为 `callback(err, docs)`。
  `AsyncBulkWrite(coll, operations, [opts], cb)`：`operations` 为操作数组，每条用 `op` 字段区分——
  `{ op = "insertOne", doc = {...} }`、`{ op = "updateOne", filter = {...}, update = {...} | pipeline = {...}, upsert = true }`、
  `{ op = "updateMany", ... }`、`{ op = "replaceOne", filter = {...}, doc = {...}, upsert = true }`、
  `{ op = "deleteOne", filter = {...} }`、`{ op = "deleteMany", filter = {...} }`，`opts = { ordered = false }`；
  结果为 `{ inserted, matched, modified, deleted, upserted }`。
  `AsyncFindOneAndUpdate(coll, filter, update, [opts], cb)`（`update` 传数组自动走 pipeline）、
  `AsyncFindOneAndReplace(coll, filter, replacement, [opts], cb)`、`AsyncFindOneAndDelete(coll, filter, [opts], cb)`；
  `opts = { return_document = "before"|"after"|true|false（或 return_after = true）, upsert = true, sort = {...}, projection = {...} }`，
  回调 `callback(err, doc)`，无匹配时 `doc = nil`。Lua 示例：

  ```lua
  local err, r = mongo.SyncBulkWrite("player_data", {
      { op = "insertOne", doc = { player_id = "1001", level = 1, exp = 0 } },
      { op = "updateOne", filter = { player_id = "1002" },
        update = { ["$inc"] = { exp = 10 } }, upsert = true },
      { op = "deleteMany", filter = { exp = { ["$lt"] = 0 } } },
  }, { ordered = true })
  -- r.inserted / r.matched / r.modified / r.deleted / r.upserted

  local err, doc = mongo.SyncFindOneAndUpdate("player_data", { player_id = "1001" },
      { { ["$set"] = { exp = { ["$add"] = { "$exp", 10 } } } } },
      { return_document = "after" })
  local err, deleted = mongo.SyncFindOneAndDelete("player_data", { player_id = "1001" })
  ```
- **BSON↔Lua**：Lua integer → BSON int64（雪花 ID 等大整数不丢精度）、浮点 number → double；
  键为连续 1..n 的表 → array，其余表 → document；ObjectId → 十六进制字符串、Date → 毫秒整数、
  Decimal128 → 字符串、Binary → 原始字节字符串、Regex/Timestamp → 小表。嵌套深度上限 64。
- **配置校验**：`mongodb.host` 非空时服务启动期同步建池并 ping，失败即启动失败；
  非回环地址必须配置口令。`GB_MONGO_*` 为可选 .env 键（未定义时按空串处理）。
  指标：`gb_mongo_connected`、`gb_mongo_ops_total`、`gb_mongo_op_errors_total`、`gb_mongo_queue_depth`。
- **启停**：阶段 1 关闭钩子 `CloseMongo()` 与 `CloseRedisPool()` / `ClosePgConnection()` 并列，
  排空已入队 op 任务后销毁连接池。

## 1. 断线会自动重连

| 组件 | 初始退避 | 最大退避 | 做法 |
|---|---|---|---|
| Redis | 200 ms | 5000 ms | 指数退避 `200 << n`，`SetAutoReconnect(true)` 开启 |
| PostgreSQL | 300 ms | 5000 ms | 指数退避 `300 << n`，达到上限封顶 5s |
| NATS | 2000 ms | — | 库自带：无限重试 + 抖动（`SetMaxReconnect(-1)`、`ReconnectWait(2000)`、`ReconnectJitter(500, 2000)`） |
| ETCD | — | — | 连接失败计入 `gb_etcd_connect_failures_total`，由上层 Watch/KeepAlive 重建 |
| MongoDB | — | — | `mongocxx::pool` 自带服务发现与选主重试（受 `server_selection_timeout_ms` 约束） |

几条行为约定：

- **主动 `Disconnect()` 不会触发重连**，只有被动掉线才重连。
- 重连有代数（`io_epoch_`）：旧连接迟到的回调不会误杀刚建好的新连接。
- 断线期间发出的 NATS 消息计入 `gb_nats_messages_dropped_total`，不会假装成功。
- 连接状态与重连次数都有指标：`gb_redis_connected`、`gb_redis_reconnect_attempts_total`、`gb_redis_reconnect_success_total`；
  PG 前缀 `gb_pg_`；NATS 为 `gb_nats_connected` / `gb_nats_disconnects_total` / `gb_nats_reconnects_total`。
  完整清单见 [可观测模块](../../base/observability/README.md)。

## 2. 配置校验：写错就报清楚原因

C++ 侧 `LoadDbConfig` / `LoadRedisConfig`（db 服务启动时）、`LoadMongoConfig`（`mongodb.host` 非空时）
逐项检查主机、端口、超时、口令（PG 额外校验库名）；Lua 的 `redis.Connect` / `pg.AsyncConnect` / `mongo.Connect`
同样先校验再连，非法配置直接拒绝并回调错误。PG / Redis / Mongo 的 `Async*` 在未连接、
空 SQL / 空集合名、未设置库、参数类型非法时也一律走错误回调（不再静默丢弃），避免协程 `Await` 永久挂起。
`redis.Await` / `pg.Await` / `mongo.Await` 内部统一用 `table.pack` + 显式边界 `unpack`，中间参数为 `nil` 也不会错位；
三者都为每个 `Async<Name>` 自动生成对应的 `Sync<Name>` 语法糖（如 `redis.SyncGet(k)`、`pg.SyncQuery(sql)`、
`mongo.SyncFindOne(coll, filter)`，等价于 `Await("<Name>", ...)`，必须在协程内调用）。
口令规则见 [安全模块](../../base/security/README.md)：PG 必须有口令，Redis / MongoDB 非回环必须有口令。

## 3. trace_id 在异步回调里不丢

异步调用容易丢"提交时是哪条请求"，统一用 `gb::trace::WrapCallback(fn)`：
提交时捕获当前线程的 trace_id，回调执行时还原，日志里的 `tid=` 能串起全链路。

- Redis：异步命令提交处包住 `on_reply`。
- PG：query / exec / 参数化 / 连接 / 事务等回调统一包住。
- NATS：通过消息头 `X-Trace-Id` 传递（**不改 30 字节 `Meta` 线协议**），订阅回调与请求应答在投递 Worker 时还原。

细节见 [可观测模块 trace_id 章节](../../base/observability/README.md)。

## 4. etcd 服务注册契约（C++ 与 Go 共用）

`service_registry.*` 与 Go 的 `internal/common/etcdclient/registry.go` 写同一份 `ServiceInstance` JSON：
`service / app_type / instance / group / tcp_addr / http_addr / admin_addr / load / capacity / weight`，全部字段都写，空值不省略，双方都能解码对方的值。

- 主键 `/<cluster>/services/<name>/<instance>` 必写；`group >= 0` 时附加 `/<cluster>/groups/<group>/<name>/<instance>`；未分组（`group < 0`）不写组键。
- `game` 和 `gateway` 才参与分组：`group` 来自启动参数 `-g`（默认 1，scene 与 Go 服务固定 -1）；`weight` 来自 `-w`，只有 game 填（其他服务填 0），db 把在线 game 的 `weight` 按组相加实时聚合组权重；`load` 目前只有 game 上报，`capacity` 只有 game 填 `capacity_per_game`。
- 地址一律 `<advertise_ip>:<port>`，不带 scheme；`service_types.kinds` 没声明的端点写空串。
- Go 没有独立 admin 端口，`admin_addr` 与 `http_addr` 相同。
- 如果 etcd 里还看到旧的 `http://...` 字符串值，说明跑的是旧 Go 编译产物，重新 `go build` 即可。

片归属表**不在 etcd**，放 Redis hash `<cluster>:slices`（field=十进制 slice_id，value=`SliceRoute` JSON），
读写统一由 db 的 `server/db/core/scene_store/scene_store.cppm` 代理：game 进场景时发 `db.req`（`slice.resolve`），
db 在一条 Lua 里 `HGET` 命中即返回、未命中则 `HSETNX` 首次登记并直接返回权威归属；
**不走 pub/sub 通知、game 侧不缓存本地快照**，每次需要时现查一次（玩家当前位置同理由 db 代理：
`<cluster>:player_scene:<player_id>` → `PlayerScene` JSON，进入/切图成功后覆盖写，离开/离线按 `scene_instance + slice_id`
条件删，长 TTL 只作删除丢失兜底，见 `scene_store.*` 与 db 服务说明）。
`slice_directory.*` 仅保留跨服务共用的纯逻辑（片 ID 位域、field 编解码、JSON、候选取模，不碰网络、可单测）。
归属是不容丢的业务状态，**Redis 需开启 AOF（`appendonly yes`）**；客户端拿 game 下发的 `kcp_addr` 直连
scene 后，**scene 进程内**「片 ID → Worker」的映射是业务专属状态，放
`cpp_services/server/scene/core/slice_worker/slice_worker.cppm`，不属于公共层。

## 5. 和 Go 服务怎么互通

NATS 与 HTTP 是跨语言通道；NATS 消息体前统一带 30 字节 `Meta`（Go 侧 `internal/common/protocol` 对齐）。
Go 公共层的对应实现：`internal/common/logging`（zap+lumberjack）、`internal/common/metrics`（`gb_go_*`）、
`internal/common/etcdclient`（clientv3 + lease 注册，对应这里的 `EtcdManager`）。
详见 [Go 服务架构](../../../go_services/README.md)。

## 6. 怎么验证

```bash
# 单元测试：假 Redis 服务端断线 → 指数退避重连 → Ping 恢复
build/Debug/Debug/bin/gb_tests "[unit]" --test-case "*redis*"

# Lua 集成测试（需要外部 Redis/PG/MongoDB/NATS/ETCD）
GB_TEST_PG_PASSWORD=... GB_TEST_REDIS_PASSWORD=... \
GB_TEST_MONGO_HOST=... GB_TEST_MONGO_USER=... GB_TEST_MONGO_PASSWORD=... \
build/Debug/Debug/bin/gb_tests "[lua-integration]"
```

MongoDB 集成测试：`tests/lua/integration/mongo_test.lua`（未配置 `GB_MONGO_*` 时可用 `GB_TEST_MONGO_*` 覆盖，
认证库用 `GB_TEST_MONGO_AUTH_SOURCE`）。完整说明见 [测试手册](../../../tests/README.md)。

## 7. 同步阻塞接口（C++，仅非 Worker 线程）

Redis / PostgreSQL / MongoDB 都提供 C++ 阻塞同步接口，供离线工具、启动脚本、单测等非 Worker 线程使用：

| 组件 | 同步入口 | 返回约定 | 备注 |
|---|---|---|---|
| MongoDB | `MongoManager::SyncPing / SyncInsertOne / SyncFindOne / SyncFind / SyncCount / SyncUpdateOne / SyncUpdateMany / SyncReplaceOne / SyncUpsert / SyncDeleteOne / SyncDeleteMany / SyncRunCommand` | `MongoStatus` 或 `std::pair<MongoStatus, T>` | 在调用线程直接取池连接执行，不经 op 线程池，不受 `queue_capacity` 限制，并发受 `pool_size` 约束 |
| PostgreSQL | `PgConnection::QuerySync / ExecuteSync / BeginSync / CommitSync / RollbackSync`（已有 `ConnectSync / CloseSync`）；`PgConnectionGroup::ConnectPrimarySync / QuerySync / ExecuteSync` | `DbResult`（含 `is_ok/error/affected_rows`）或 `bool` | 基于异步管道等待回调，libpq 仍在 IO 线程非阻塞执行；`ExecuteSync` 返回 `DbResult` 保留错误信息 |
| Redis | `RedisConnection::SyncSet / SyncGet / SyncDel / SyncExists / SyncIncr / SyncIncrBy / SyncH* / SyncL* / SyncZ* / SyncExpire / SyncTTL / SyncPing / SyncCall / SyncEval` | 无值命令返回 `RedisError`，有值命令返回 `std::pair<RedisError, T>` | 基于异步命令等待回调；未连接立即返回 `"not connected"`；等待超时 `max(1000, timeout_ms + 2000)` ms |

三条共同约定：
- **只能在非 Worker 线程调用**：禁止在 Worker 帧循环、Lua 协程，以及各自 IO 线程（Redis/PG）或 op 线程回调中调用；在各自 IO 线程上调用会立即返回错误而不是死锁。
- 错误通过返回值携带（不抛异常），失败原因与异步回调一致。
- Lua 侧不提供阻塞版本——Lua 协程请用 `Await`，或同义的 `Sync<Name>` 语法糖
  （`redis.SyncGet(k)`、`pg.SyncQuery(sql)`、`mongo.SyncFindOne(coll, filter)`、`h:SyncFindOne(...)`），
  内部仍是非阻塞的 `yield/resume`，只能在协程里调用。

## 常见疑问

- **断线时业务调用会怎样？** 调用失败并回调错误；重连成功后自动恢复。NATS 断线期间的发布计入 dropped 指标。
- **能关掉重连吗？** `SetAutoReconnect(false)`；主动 `Disconnect()` 也会停掉重连调度。
- **为什么指标看不到？** 指标按首次使用出现，要有实际连接/重连事件。
- **改配置要重启吗？** 中间件地址启动时读取，要重启；Lua 脚本逻辑可以热重载，见 [Lua 与热重载](../script/README.md)。
