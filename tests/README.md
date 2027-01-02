# tests/ — 单元测试 / Lua 绑定测试 / 微基准 / 宏基准

项目唯一的测试体系：一个可执行文件 **`gb_tests`**（Catch2 v3），用 tag 划分五套用例。
`[unit]` / `[microbench]` / `[macrobench]` / `[lua-unit]` 自己就能跑；
`[lua-integration]` 需要外部 Redis / PostgreSQL / NATS / ETCD，且要在 `.env` 或环境变量里提供口令。

> 📖 想看"这个模块是干什么的、平时怎么用"，请从 [项目手册总索引](../docs/README.md) 进入各模块目录下的 README；
> 本文件只讲测试体系本身。

## 目录结构

```
tests/
├── CMakeLists.txt             # gb_tests 目标（根 CMakeLists 已 add_subdirectory(tests)）
├── common/                    # 公共测试设施
│   ├── test_common.cppm       # 模块 gb.test.common：等待工具、报文构造、RawTcpClient、回环服务器、echo 客户端、微基准计时（S9 合并原 5 个头）
│   └── test_main.cpp          # Catch2 入口：静默日志（GB_TEST_LOG_LEVEL 可开启）
├── unit/                      # 单元测试（tag: [unit]），按 common 模块分目录
│   ├── app/ config/ ctrl/ log/ misc/ msgpack/ security/ timer/ worker/
│   ├── buffer/ middleware/ observability/ server/
│   └── network/http/ network/io/ network/router/ network/rpc/
├── microbench/                # 微基准   （tag: [microbench]）
├── macrobench/                # 宏基准   （tag: [macrobench]）
├── lua/                       # Lua 绑定测试
│   ├── framework.lua          # 极简 Lua 测试框架（断言 / wait_until / 协程驱动）
│   ├── lua_runner.cppm/.cpp   # 模块 gb.test.lua：C++ 驱动，初始化 Worker+Lua、加载脚本、泵帧循环、超时中止
│   ├── lua_test_cases.cpp     # Catch2 入口：[lua-unit] / [lua-integration]
│   ├── lib/env.lua            # 集成测试连接配置（环境变量可覆盖）与 key 生成
│   ├── unit/                  # Lua 单元测试（tag: [lua-unit]）
│   ├── integration/           # Lua 集成测试（tag: [lua-integration]）
│   └── legacy/                # 归档的历史手工/旧版 Lua 测试脚本（仅参考，不被测试入口收集）
└── scripts/
    ├── run_tests.py           # 一键运行脚本（跨平台）
    └── run_tests.bat          # Windows 包装
```

## 构建

```bash
cmake --preset conan-debug
cmake --build --preset conan-debug --target gb_tests --parallel
```

产物位于 `build/<config>/<config>/bin/gb_tests(.exe)`。

## 运行

```bash
# 直接运行
gb_tests.exe [unit]              # 仅单元测试
gb_tests.exe [microbench]        # 仅微基准
gb_tests.exe [macrobench]        # 仅宏基准
gb_tests.exe [lua-unit]          # 仅 Lua 单元测试（不需要外部服务）
gb_tests.exe [lua-integration]   # 仅 Lua 集成测试（需要外部中间件）
gb_tests.exe                     # 全部（按套件分进程依次运行）

# 或使用脚本（自动定位可执行文件）
python tests/scripts/run_tests.py unit
python tests/scripts/run_tests.py lua-unit lua-integration
python tests/scripts/run_tests.py all
python tests/scripts/run_tests.py unit --extra -s        # 透传 Catch2 参数
```

**"全部"为什么分进程**：`[unit]` 里的 `[noworker]` 用例要求"无 Worker 上下文"
（`WorkerManager::GetCurWorker()` 为空），而 Lua 套件会 `InitMainWorker()` 设置这个
thread_local 状态；两者在同一进程里互斥。旧 `test/unit_test` 用"正常模式 / headless
子进程"两套进程规避，合并成单一可执行文件后由入口按套件分进程保持隔离
（Windows 用 `_spawnv`、Linux 用 `system`），与 `run_tests.py all` 完全一致。
命令行里只要出现 `[...]` 筛选表达式或 `--list*`，就走 Catch2 原生单进程模式。

Lua 集成测试默认连接 `resource/config/.env` 中的地址（由 `lua_runner.cpp` 注入 `_gb_test_env`），
可用 `GB_TEST_*` 环境变量覆盖（**口令不写死在仓库里，运行 `[lua-integration]` 前须在 `.env` 或环境中提供**）：

```bash
export GB_TEST_REDIS_PASSWORD=<Redis 口令>
export GB_TEST_PG_PASSWORD=<PG 口令>
export GB_TEST_MONGO_HOST=192.168.31.186 GB_TEST_MONGO_USER=fys
export GB_TEST_MONGO_PASSWORD=<MongoDB 口令> GB_TEST_MONGO_AUTH_SOURCE=admin

GB_TEST_REDIS_HOST / GB_TEST_REDIS_PORT / GB_TEST_REDIS_PASSWORD / GB_TEST_REDIS_DB
GB_TEST_PG_HOST / GB_TEST_PG_PORT / GB_TEST_PG_USER / GB_TEST_PG_PASSWORD / GB_TEST_PG_DATABASE
GB_TEST_MONGO_HOST / GB_TEST_MONGO_PORT / GB_TEST_MONGO_USER / GB_TEST_MONGO_PASSWORD / GB_TEST_MONGO_AUTH_SOURCE
GB_TEST_NATS_URL
GB_TEST_ETCD_URL
```

常用 Catch2 参数：`-s` 打印每条断言、`--success` 显示通过详情、`"[unit][protocol]"` 精确筛选、
`--reporter xml` 输出 XML。

默认日志完全静音；如需排查可设置环境变量：

```bash
GB_TEST_LOG_LEVEL=info gb_tests.exe "[unit][framing]"
```

## 用例清单

### 单元测试 `[unit]`

| 文件 | 覆盖内容 |
|---|---|
| `unit/network/protocol_test.cpp` | `ValidateMessageHeader` 合法/非法（魔数、负数、零长度、超上限、溢出、长度不一致）、`ReadMeta` 合法读取与 6 类非法输入、Meta/Header 的紧凑布局 |
| `unit/network/framing_test.cpp` | 真实 TCP 栈端到端：合法帧投递、分片重组、粘包顺序、`meta_size=0` 纯数据帧、5 类畸形帧断链、半帧断开恢复、8 客户端并发收发 |
| `unit/network/route_table_test.cpp` | `LockFreeRouteTable` Bind/Unbind/Freeze/Lookup、覆盖与拆分、快照隔离、4 读线程 + 200 轮改写并发不崩溃 |
| `unit/network/flow_controller_test.cpp` | 无限制模式、配额扣减/耗尽/充值欠债语义、`pause_read`/`resume_read` 保存还原、并发扣减不超发 |
| `unit/buffer/buffer_test.cpp` | `WriteBuffer`/`ReadBuffer` 往返、空缓冲、跨多块扩展、Reserve/SetData、Next/BackUp/Skip/ByteCount、`Append(ReadBuffer*)` |
| `unit/buffer/compression_test.cpp` | LZ4 / Gzip / Zlib 小数据、空数据、单字节、1MB 多块可压缩/随机往返、未知类型返回空指针；畸形 LZ4 块/未终止 varint/超单块上限拒绝且不发布负长度；gzip 截断/损坏被当作错误而非正常 EOF；多 gzip member 拼接时输出上限累计生效；`DecodeCompressedPayload` 拒绝截断/超限并完整返回合法数据；块流 BackUp/Skip 边界 |
| `unit/network/rpc/rpc_decode_reject_test.cpp` | RPC/Net 处理器解码边界：gzip 压缩 protobuf 正常解码与截断/长度不符/非法压缩类型拒绝；msgpack 非法/截断参数拒绝且不以默认值调用 handler；LZ4 压缩 msgpack 帧（完整/截断/内层尾随垃圾）与压缩 protobuf 参数（合法/损坏）|
| `unit/timer/timer_test.cpp` | 一次性定时器、循环定时器、系统定时器、到期顺序、回调异常隔离、关闭模式拒绝新注册并取消未到期、剩余时间查询 |
| `unit/worker/thread_pool_test.cpp` | 初始化/任务执行/`IsThreadPoolThread`、停止后丢弃任务、重复启停、4 线程并发投递 1000 任务；`size=0` 不启动且丢弃计数、投递/执行/耗时/积压指标（注入独立 `Registry`） |
| `unit/middleware/redis_value_test.cpp` | 所有类型工厂与 `as_*` 容错转换、数组/键值对、`FromReply` 覆盖 NIL/INT/DOUBLE/BOOL/STATUS/ERROR/ARRAY/MAP |
| `unit/middleware/db_value_test.cpp` | `DbValue` 全标量类型构造读取、可空、自定义类型标签、`DbFieldTypeName` 全枚举覆盖 |
| `unit/msgpack/msgpack_test.cpp` | 标量/容器/多参数往返、截断数据返回错误码不崩溃、200 轮随机字节不崩溃 |
| `unit/misc/misc_test.cpp` | MD5 已知向量（含 640 字节多块输入）、端点格式化与解析、`strutil` 工具、`ResPath` 路径规范化 |
| `unit/ctrl/shutdown_test.cpp` | `ShutdownManager` 初始状态、四阶段回调顺序与重入推进、手动 `NextPhase`、`ForceShutdown`、幂等与带超时等待 |
| `unit/config/config_validate_test.cpp` | `strutil::parse_port`/`parse_int` 边界与整串校验、`AppTypeMgr::TryGetServerIpPort` 正常读取及缺失节点/非法字段/语法错误/文件缺失的明确报错 |
| `unit/middleware/mongo_test.cpp` | `MongoConfig` 默认值 / `MongoUriEncode` / `BuildUri`（认证转义、IPv6、超时参数、URI 不含库名）；`LoadMongoConfig` 完整配置/默认值/可选 `GB_MONGO_*` 与非法校验；库名/集合名校验；Lua 表↔BSON 往返（int64 精度、数组/文档判定、ObjectId/Date/Decimal128/Binary/Regex/Timestamp/Null 转换、错误输入）；`MongoManager` 未初始化立即回调 `NotInitialized`、非法 db/coll 入队前立即回调 `InvalidArg`；`Sync*`/`Co*` 未初始化/非法参数直接返回（设 `GB_TEST_MONGO_HOST` 时额外跑实连增删改查/批量插入/聚合/管道更新/索引创建列举删除/删集合/RunCommand/重复键错误/批量写 bulkWrite/原子读改 findOneAndUpdate·Replace·Delete/协程接口） |
| `unit/middleware/redis_reconnect_test.cpp` | 内嵌假 Redis 服务端：`SetAutoReconnect` 启用后服务端主动断线 → 指数退避自动重连 → `AsyncPing` 恢复；主动 `Disconnect()` 后不再重连；重连尝试/成功计数与 `gb_redis_connected` 变化；`Sync*` 未连接/IO 线程调用立即返回错误、假服务端上同步 `Ping/Set/Get/Call` 往返；设 `GB_TEST_REDIS_*` 时实连覆盖 KV/Hash/List/ZSet/Expire/TTL/Call/Eval |
| `unit/network/json_response_test.cpp` | `gb::http::ToJson`/`ApiResponse`/`DataResponse<EmptyData>` 字段与顺序；含引号/反斜杠/换行的字符串经 glaze 转义后可反解；错误应答可反序列化 |
| `unit/config/config_value_test.cpp` | `gb::config::ResolveValue`/`ResolveSecret`：字面量 trim 与空口令拒绝、`env:` 注入（存在/未设置/空串/缺名）、`file:` 注入（去 CR/LF/空文件/文件不存在/缺路径） |
| `unit/log/log_config_test.cpp` | `logcfg::ParseLevel`/`LevelName`；`LoadOptions` 缺省与 `<log>` 全属性、非法级别/布尔/大小/路径穿越/坏 XML 报错；运行时 `SetRuntimeLevel` 切换与恢复 |
| `unit/observability/admin_config_test.cpp` | `ops::LoadAdminConfig`：文件/XML/服务节点缺失、未配置端点时 enabled=false、token 缺失/过短/env 未设置/合法注入、ip 为空、port 越界 |
| `unit/observability/admin_server_test.cpp` | 真实回环 HTTP：`/healthz` `/livez` `/readyz`（200/503 与逐项检查）、Bearer 鉴权 401、`/metrics` Prometheus 文本与注册表指标、`/version`、`/admin/log/level`（JSON/query/400）、404、Stop 幂等 |
| `unit/observability/metrics_test.cpp` | `metrics::Registry` Counter/Gauge 读写与 Prometheus 渲染格式、负增量/空名忽略、4 线程并发递增不丢计数；标签隔离与转义渲染；Histogram 累积分桶/`_sum`/`_count`（含带标签）；`# HELP` 输出、类型冲突忽略与 `Reset` |
| `unit/observability/metrics_instrumentation_test.cpp` | 真实 LoopbackServer：连接计数 `gb_connections_total/current`、消息收发计数与字节数、断链后连接数回落；`RpcCall` 无会话时 `gb_rpc_failed_total` 递增；NATS 未连接发布计入 `gb_nats_messages_dropped_total` |
| `unit/security/password_hasher_test.cpp` | `PasswordHasher`：Argon2id PHC 格式前缀与校验、随机盐（同密码两次哈希不同）、错误密码/空输入失败、历史 MD5 等非 Argon2id 格式被拒绝、旧参数 Argon2id 标记需重算、非法格式失败、`DummyHash` 合法且不接受任意密码；`ValidateUsername`/`ValidatePassword` 规则与通用错误文案 |
| `unit/security/session_token_test.cpp` | `GenerateSessionToken` 64 位小写十六进制且每次不同、格式校验拒绝非法输入、SHA-256 标准向量与 `HashSessionToken`、`ConstantTimeEquals` 语义、`RandomHex` 长度/上限 |
| `unit/security/rate_limiter_test.cpp` | `FixedWindowLimiter`：窗口内放行 limit 次后拒绝、窗口滚动重置、不同 key 隔离、`Prune` 清理过期、`max_keys` 满表时拒绝新 key 且不清空已有计数、非法参数拒绝、`Reset` |
| `unit/script/lua_sandbox_reload_test.cpp` | Lua 生产沙箱（io/debug/ffi/jit 关闭、os 白名单、load/dofile/string.dump 禁用、package.loadlib 剥离）；require 仅允许脚本根目录模块并拒绝 `../` 与绝对路径；脚本快照 sha256 指纹随修改变化；预检编译定位语法错误且不执行脚本；`LuaReloadManager` dry_run 成功/失败与无 last-good 时回滚拒绝；主线程入口默认 `common/main_worker.lua` 与 `lua.main_entry` 外部切换、路径归一化 |
| `unit/observability/trace_test.cpp` | trace_id 生成/校验/归一化（空/过短/非 hex/空白与换行注入均拒绝并重新生成）；`ScopedTrace` 嵌套恢复；`WrapCallback` 同步/跨线程与空回调；`gb::log::*` 有/无上下文前缀；真实回环 HTTP：`X-Trace-Id` 请求头归一化继承、缺省自动生成、非法忽略、handler 上下文与响应头回写、HTTP Client 自动附带当前 trace_id |
| `unit/msgpack/msgpack_codec_test.cpp` | **迁自旧 `test/unit_test`**：int8~uint64 全整数族、float/double/bool/nil/enum/时间点、string/binary、vector/list/map/set/unordered 容器与嵌套、tuple/多参数、`Packer`/`Unpacker` API、编码格式与错误码，40 用例 |
| `unit/network/route_test.cpp` | **迁自旧 `test/unit_test`**：`LockFreeRouteTable` 区间绑定/重叠覆盖/拆分/Freeze 发布、`RouteTable` resolver 与 worker 注册、`Router` 实体/服务路由、`SequenceId` 编解码、`Meta` 字段与 `MsgMode`，27 用例 |
| `unit/worker/sharding_test.cpp` | 多逻辑 Worker 分片：`ShardIndexOf` / `ShardWorkerIndex` 混合哈希与范围、低 10 位恒 0 的 Snowflake ID 分布、`ShardSet` 每片独立对象及按下标/Worker 下标访问、`Router::ResolveWorkerIndex`（Stateful 实体绑定 / Stateless hash 与 `ShardWorkerIndex` 一致 / 运行期 `SubmitBindSingle`/`SubmitUnbind` 冻结后生效与回调 / 未绑定兜底类型）、`NetworkManager` 按 Worker 槽位查找与槽位 0 回退、`RuntimeConfig` 的 `worker:` 段解析与 1..64 范围校验、`nats.Subject` 契约 |
| `unit/server/scene_shard_test.cpp` | scene 分片纯逻辑：运行期 `OwnsWorker` 线程归属判断（不含选址公式）、同场景多玩家进入/遍历/同片切图/离开与空场景回收、重复进入幂等、`SetSession` 与计数；`EvictPlayer` 断线强制移出并回收空场景 |
| `unit/server/pg_catalog_test.cpp` | SQL 目录契约：标识符白名单、`V<序号>__<描述>.sql` 文件名解析、目录扫描与库/版本排序、版本不连续或重复与非法目录名拒绝、`schema_migrations` 版本表契约、真实 `resource/sql` 目录启动守护（三业务库、V1 连续、文件非空、game 已有 V2） |
| `unit/server/slice_worker_table_test.cpp` | 片 ID → Worker 全局映射表：首次登记确定性与查表不漂移、无/单 Worker 边界、显式 `Rebind`/`Release`（迁移/片销毁）、`Init` 重新拓扑清表与上限钳制、并发首次登记同一片结果一致；片选址公式的唯一测试点 |
| `unit/server/gateway_module_test.cpp` | gateway 模块：SessionTable / SessionDirectory 绑定解绑与顶号重绑、Take/TakeMissed/TakeExpired 携带会话信息、`ForwardRouter` 按编号查清单转发（黑名单 / 内部段 / TCP 专线 / NATS / 未登记 / 清单写歪兜底）、GameLink 增删改差异与 etcd 组键事件驱动同步；`CopyRelayPayload` 原始字节中转按 Meta 后游标读取（含二进制/空 body、长度不符/超限/空缓冲拒绝且不交付半截内容） |
| `unit/server/game_module_test.cpp` | game 模块：PlayerTable / GateSelector、协议转换、GameLoginService 登录编排（含实时读取可变的 gate 目录）、PlayerTable 移出与 `RemovePlayerOnOffline` 的 epoch 校验 |
| `unit/middleware/service_directory_test.cpp` | etcd 通用服务目录快照：按 group/service/instance 排序与过滤、增删改实时生效、非法值等同下线、未连接 etcd / 空前缀启动失败 |
| `unit/middleware/service_registry_test.cpp` | 10 字段服务实例 JSON 契约（含 `weight`，C++/Go 双向解码）、注册键集合（`group < 0` 不写组键、空组/非法值边界） |
| `unit/network/message_catalog_test.cpp` | 清单加载/编号公式、重复编号与 index 越界、protected 未登记、`ValidateRoutes` 段位路由自校验（transport/app/subject/同段位一致/墓碑与进程内段跳过）、黑名单与 protected 保护 |
| `unit/config/runtime_config_test.cpp` | `config.yml` 校验：不再要求 `groups:` 段（残留也被忽略）、`service_types` 的 name→app_type 反查、`worker` 范围、旧 `message_routes` 残留忽略；`MessageCatalog::ValidateRoutes` 清单自校验各写歪分支、真实配置守护测试 |
| `unit/middleware/nats_shard_dispatch_test.cpp` | NATS 分片分发骨架：一个主题多个编号各进各的回调、精确编号优先/默认回调/槽位 0 兜底、`Request` 分发且 `reply_to` 透传 / `Response` 不进表、越界与重复登记、`ResolveShardWorkerIndex`（Stateless/Stateful/未绑定/无 Worker）、身份补全异常安全、组合链路同玩家同线程与 Stateful 一次投准、请求/回包边界 |
| `unit/server/player_picker_test.cpp` | `PlayerPicker` 带权重组环：空/单组/多组按权重分配、机器权重放大有效容量（`load >= capacity*weight` 满载）、环节点超上限等比压缩、`Clear`/未初始化防护 |
| `unit/server/group_ring_test.cpp` | `GroupWeightsFromGames` 从在线 game 聚合组权重（同组 `-w` 相加、缺失/0 按 1、未分组/非法实例/非 game 忽略）；`DynamicGroupRing::Sync` 空→有→叠加→新组→不变不重建→组下线→全下线清空；非法 `virtual_nodes` / 空依赖防护 |
| `unit/server/gateway_directory_test.cpp` | db 在线 gateway 目录：`DynamicGroupRing` 从在线 game 的 `-w` 聚合组权重定组 → 同组在线 gateway 中按玩家稳定选点、地址上下线即时生效、组内 game 全下线后自动落到仍有 game 的组、IsOnline 判断 |
| `unit/middleware/nats_subject_test.cpp` | 共享契约 `tests/fixtures/nats_subjects.yml` 全量构造/解析、队列名、非法输入；scene 离线通知 subject 与未分组通配订阅构造 |
| `unit/worker/scheduler_test.cpp` | **迁自旧 `test/unit_test`**：`ThreadPool` Init/Stop/重复 Init/嵌套 Execute/PendingCount/drain、`ThreadPoolScheduler` Execute/schedule/stat 与无 Worker 回退、`WorkerExecutor` 自定义 dispatch/拷贝移动/静态工厂，30 用例 |
| `unit/network/kcp_listener_test.cpp` | **迁自旧 `test/kcp_listener_test/main.cpp`**：KCP 分支 + 多连接分发，4 客户端 × 20 轮回显（100B/4KB/64KB，跨 1376B 分段）、keep_alive(2s) 超时后会话关闭与重建，原独立程序改为 Catch2 用例 |

**全量补覆盖时新增（按模块落目录）**：

| 文件 | 覆盖内容 |
|---|---|
| `unit/misc/atomic_test.cpp` | `misc/atomic.h` 全部原子工具（含 64 位变体、CAS/swap 成功与失败分支）、4 线程 × 1000 次并发旧值不重复 |
| `unit/misc/singleton_test.cpp` | `Singleton` 唯一性、不同类型隔离、不可拷贝、8 线程首次访问一致 |
| `unit/misc/util_string_test.cpp` | `trim_view`/`trim` 一致性、`format` 长度（含 SSO 短串）、`replace` 计数与增长、`split` 空段、`parse_port`/`parse_int` 严格整串 |
| `unit/misc/env_file_test.cpp` | `.env` 注释/空行/`export`/引号/CRLF/重复 key/非法 KEY/未闭合引号/`ReadEnvFile` 缺失文件 |
| `unit/misc/process_io_context_test.cpp` | 共享 IO 池未注册态 `HasPool`/`TryGet` 与 `Clear` 幂等 |
| `unit/app/types_test.cpp` | `APP_TYPE` 连续性、`IsValidAppType` 边界、`GetAppName` 全覆盖 |
| `unit/ctrl/signal_handler_test.cpp` | `SignalHandler` Initialize/Cleanup 幂等与标志复位（不真发信号） |
| `unit/buffer/buffer_pool_test.cpp` | `TranBufPool` 块大小/容量 factor 0..9、引用计数写时复制、并发 add_ref/free |
| `unit/buffer/buffer_handle_test.cpp` | `BufferHandle` 两种构造与 union 字段语义 |
| `unit/buffer/lz4_raw_test.cpp` | 原始 LZ4 API：`compressBound`、往返（含 64KB ctx 分支）、ctx/未知输出尺寸版本、截断流返回负值 |
| `unit/middleware/db_result_test.cpp` | `DbField`/`DbRow`/`DbResult` 行迭代、空行兜底、AffectedRows/Error 模式 |
| `unit/middleware/middleware_config_test.cpp` | `DbConfig`/`RedisConfig` 缺省值与默认端口（含 `pool_size` 缺省 1）；`BuildPgConnString` 连接串契约（默认端口、sslmode、timeout 覆盖）与非空 `schema` 注入 `options=-csearch_path=` 的 dev/test/prod 隔离 |
| `unit/middleware/pg_connection_group_test.cpp` | 连接组门面契约：`Init` 连接数与固定 `Primary`、`Acquire` 与 `HealthyCount`、无健康连接时 `AsyncQuery`/`AsyncExecute` 返回错误结果、`AsyncClose` 全部完成才回调；`Sync*` 无健康连接/未连接/IO 线程返回错误（不死锁）；设 `GB_TEST_PG_*` 时实连覆盖 `ConnectPrimarySync`、`QuerySync`（含参数化）、`ExecuteSync`、`BeginSync/CommitSync/RollbackSync` 与 SQL 错误信息 |
| `unit/network/http/status_code_test.cpp` | 状态码 reason phrase 双向映射、全表往返与编号前缀 |
| `unit/network/http/utility_test.cpp` | 大小写不敏感比较/哈希、Percent 编解码与非法序列、QueryString 往返、ScopeRunner 停止语义 |
| `unit/network/http/crypto_test.cpp` | Base64 已知向量与往返、`to_hex_string`、MD5/SHA1/SHA256/SHA512 向量、多轮迭代、stream 版本、pbkdf2 |
| `unit/network/rpc/rpc_timer_pool_test.cpp` | `RpcTimerPool` Acquire/Release/PreWarm 计数与复用、thread_local 池隔离 |
| `unit/network/rpc/rpc_function_help_test.cpp` | `function_traits`/`tuple_tail_t` 编译期契约、`GetMsgData` 切片 |
| `unit/network/io/buffer_pack_test.cpp` | `PackBuffer` 单参/多参/ReadBufferPtr 透传/protobuf 值与指针分支；**守护实参不被意外移动** |
| `unit/network/io/io_service_pool_test.cpp` | `IoServicePool` 构造、Worker 查询与 `GetIoService` 轮询覆盖 |
| `unit/network/router/service_worker_type_test.cpp` | `ServiceWorkerType`/`MessageType` 段位与 stride 契约 |
| `unit/observability/metrics_facade_test.cpp` | 门面单例、独立 Registry 注入、Render 的 uptime/build_info/HELP、标签转义 |
| `unit/worker/worker_logic_interface_test.cpp` | `IWorkerLogic` 四钩子契约与虚析构 |

### Python / 工具侧用例（离线、不启动或停止任何真实服务）

| 用例 | 覆盖 |
|---|---|
| `tests/tools/test_readiness_and_identity.py` | `readiness.check`：端口仅由记录的 PID 监听才算就绪、外部进程占用判 BUSY、进程退出/身份不匹配、UDP/KCP 端口不按 TCP 监听要求、系统监听表不可用时 UNKNOWN；`readiness.ensure`：退出/启动中实例有界重试且 BUSY 结果不被重试遗漏、BUSY 端口永不停止/重试；`quick_start` 进程身份：当前进程身份往返、错误身份拒绝、旧记录缺身份时仅当可执行映像一致才认可 |

运行：`python -m unittest discover -s tests/tools -v`

真实环境 E2E 脚本（默认指向 186，可用 `GB_E2E_DB_HTTP` / `GB_E2E_LOGIN` 覆盖目标）：
- `tests/tools/e2e_http_strict.py`：对 db HTTP 端口发送原始 socket 请求，验证 C++ HTTP 严格分帧（CL+TE、冲突/非法 CL、非 chunked TE、非法 chunk/缺 CRLF/超限 → 400/413 且关闭连接；合法请求与合法 chunked 正常响应），并验证 Go login 的凭据规则与登录/注册 429 限流。

### 微基准 `[microbench]`

| 文件 | 指标 |
|---|---|
| `microbench/protocol_bench.cpp` | `ValidateMessageHeader`、`ReadMeta`、帧头长度计算 ns/op |
| `microbench/buffer_bench.cpp` | `WriteBuffer` 64B/4KB/1MB 写入、`ReadBuffer` `ToString`/`Next` 吞吐、LZ4/Gzip 压缩与解压 MB/s |
| `microbench/route_hash_msgpack_bench.cpp` | 路由表 Lookup（100 / 10000 项）、MD5 16B/1KB/64KB、msgpack pack/unpack map 与 4KB 字符串 |

### 宏基准 `[macrobench]`

`macrobench/echo_bench.cpp` 通过回环 TCP 全栈（真实 `Server`/`Listener`/`Session`/`MessageStream`）测量：

- ping-pong RTT（64B / 1KB payload 的 avg / p50 / p95 / p99）
- 流水线吞吐（64B / 1KB / 16KB / 64KB payload 的 MB/s、msg/s）
- 多连接并发（8 连接 × 50 RTT、32 连接 × 20 RTT 的 req/s）

### Lua 单元测试 `[lua-unit]`

| 文件 | 覆盖内容 |
|---|---|
| `lua/unit/msgpack_test.lua` | 整数（含 ±2^53 边界）、浮点、字符串（空串/UTF-8/NUL 字节/31/32/255/256/70000 分段长度）、布尔、多参数、20 参数、表/嵌套表、多次 unpack |
| `lua/unit/meta_test.lua` | `net.BuildMeta` / `net.ParseMeta` 全字段往返、空表默认值、枚举值、64 位字段、短数据不越界、多次解析隔离 |
| `lua/unit/proto_test.lua` | `TestMsg.new()` 默认值、setter/getter、索引边界、重复字段 `add_person`/`person_size`、`clear_*`、`create_msg` 与未知类型 |
| `lua/unit/timer_test.lua` | 一次性/循环定时器、取消与幂等、到期顺序、`RegisterSystem`、回调异常隔离 |
| `lua/unit/log_test.lua` | Info/Warning/Error 调用、空串/中文/长串/多行、连续输出 |
| `lua/unit/registration_test.lua` | `net.Listen`/`UnListen`（2 参/3 参）、重复覆盖、注销未注册、`http`/`https` 路由注册、`nats.SubscribeShardedType` raw/msgpack 两种登记 |
| `lua/unit/config_validation_test.lua` | `redis.Connect` 非法配置（空 host、端口越界、pool_size/db/timeout 越界、类型错误）返回 false；`pg.AsyncConnect` 非法配置回调 `(err, false)`；`pg.Use`/`pg.Databases` 多 database 命名连接契约（不连 PG）；PG 未连接/空 SQL 时 `AsyncQuery/Execute/Begin/Commit/Rollback/Close` 必回调错误、`pg.Await` 返回错误且保留中间 nil 参数；`mongo` API 注册、非法配置与未建连/空集合/非法 filter 的错误回调；`mongo.Use/Database/Db` 多库契约（非法库名、句柄绑定、句柄上的回调与 `Await`）；三者 `Sync<Name>` 语法糖注册齐全（Redis 用桩验证错误透传与中间 `nil` 不截断，PG/Mongo 句柄 `h:SyncPing` 点号/冒号调用不误传 `nil` 库名） |

### Lua 集成测试 `[lua-integration]`

依赖外部服务（默认 `192.168.31.186`，环境变量可覆盖），覆盖旧 `tests/lua/legacy/` 全部场景并扩展：

| 文件 | 覆盖内容 |
|---|---|
| `lua/integration/redis_test.lua` | Connect/Ping/Exists 缺失键、Set/Get/Del、SetEx/Expire/TTL、Incr/IncrBy 及错误值、Hash（HSet/HGet/HLen/HKeys/HVals/HDel）、List（LPush/RPush/LPop/RPop/LLen）、ZSet（ZAdd/ZRange/ZScore/ZRank/ZRevRank/ZCount/ZIncrBy/ZRangeWithScores/ZRem/ZCard/ZRemRangeByRank）、AsyncCall、AsyncEval、Await 协程、`redis.Sync*` 语法糖（含错误透传） |
| `lua/integration/pg_test.lua` | AsyncConnect、SELECT、DDL/参数化 Execute/Query、NULL 参数与错误 SQL、事务 Commit/Rollback、REAL/DOUBLE/TIMESTAMP/NULL 类型映射、Await（Execute/Query/Begin/Rollback）、`pg.SyncExecute/SyncQuery` 语法糖、`pg_terminate_backend` 后连接级自动重连恢复并继续查询 |
| `lua/integration/nats_test.lua` | Connect/IsConnected、原始字节 Pub/Sub + Meta 往返、Subscribe/Reply + AsyncRequest、msgpack 模式、请求超时错误、Await Request、QueueSubscribe 队列组负载均衡并与广播共存、SubscribeSharded 槽位登记与同槽位替换 |
| `lua/integration/mongo_test.lua` | Connect/IsConnected/Ping、InsertOne/FindOne（int64 精度与嵌套数组/文档）、Find（sort/limit/skip/projection）/Count、UpdateOne/UpdateMany/Upsert/ReplaceOne（含数组形态 update 自动走 pipeline）、InsertMany（含空数组校验）、Aggregate（`$match`+`$group`）、DeleteOne/DeleteMany、BulkWrite（混合 insert/update/pipeline update/replace/delete 与客户端校验）、FindOneAndUpdate/Replace/Delete（return_document/upsert/projection/无匹配返回 nil）、RunCommand、CreateIndexes/ListIndexes/DropIndex/DropCollection（唯一索引拦截重复值）、重复键/空集合/非法 filter 错误语义、Await 协程、`mongo.Sync*` 与句柄 `h:Sync*` 语法糖、多库（`mongo.Use` 切换与 `mongo.Db` 句柄隔离，同名集合/同 `_id` 互不影响） |
| `lua/integration/etcd_test.lua` | Connect/IsConnected、KV Put/Get/Modify/Rm 与键不存在错误、Add 重复拒绝、Ls/Rmdir、LeaseGrant/LeaseRevoke、Watch 事件与 CancelWatch、Await 协程 |

## 按模块找测试（速查）

改了某个模块的代码，想知道该跑哪些用例，看这张表就够了：

| 改动模块 | 建议运行的用例 |
|---|---|
| 协议 / 帧 / 传输层 | `[unit]` 中 `protocol`、`framing`、`flow_controller`；宏基准 `echo_bench` |
| 路由 / RPC / 连接指标 | `route_table`、`metrics_instrumentation`、`metrics` |
| 定时器 / 线程池 / 关闭流程 | `timer`、`thread_pool`、`shutdown` |
| 多逻辑 Worker / 分片 / NATS 路由 | `sharding`、`scene_shard`、`route`、`nats_subject`；`[lua-integration]` 的 `nats_test` |
| Lua 沙箱 / 热重载 | `lua_sandbox_reload`（含主线程入口默认值与外部切换）、`timer`（按 owner 清理）、`[lua-unit]` 全套 |
| 认证 / 密钥 / 限流 | `password_hasher`、`session_token`、`rate_limiter`、`config_value`、`admin_config`、`admin_server` |
| 日志 / 链路追踪 / 指标 | `log_config`、`trace`、`metrics`、`metrics_instrumentation` |
| HTTP / JSON 应答 | `json_response`、`trace`（HTTP 头部分）、`admin_server` |
| Redis / PG 重连 | `redis_reconnect`；`[lua-integration]` 中 `pg_test`（强杀连接后自动恢复） |
| MongoDB 中间件 | `[unit]` 的 `mongo`；`[lua-unit]` 的 `config_validation`；`[lua-integration]` 的 `mongo_test` |
| 外部中间件整体 | `[lua-integration]` 全套（需要外部服务与口令环境变量） |
| 基础工具 / 原子 / 字符串 / 单例 | `atomic`、`singleton`、`util_string`、`env_file`、`singleton`、`types` |
| Buffer 内存池 / 原始 LZ4 | `buffer_pool`、`buffer_handle`、`lz4_raw`、`buffer` |
| HTTP 工具 / 摘要 / 状态码 | `status_code`、`utility`、`crypto`、`json_response` |
| RPC 模板 / timer 池 / IO 池 | `rpc_function_help`、`rpc_timer_pool`、`buffer_pack`、`io_service_pool` |
| DB 结果集 / 中间件配置 / PG 连接组 | `db_result`、`middleware_config`、`pggroup`、`db_value` |
| PG 多 database / SQL 目录 / schema 隔离 | `pg_catalog`、`middleware_config`（`BuildPgConnString`）；`[lua-unit]` 的 `config_validation`、`[lua-integration]` 的 `pg_test` |
| 门面渲染 / Worker 接口 | `metrics_facade`、`worker_logic_interface` |

最省事的做法是全跑一遍：`python tests/scripts/run_tests.py all`。

## 基线结果

以下为 **Debug（未优化）** 构建下的一次实测，仅用于相对比较与回归判断；
Release 构建请重新运行基准获取数值。

- 单元测试：`[unit]` 425 test cases / 15670 assertions，全部通过（含从旧 `test/unit_test` 迁入的 97 个细粒度用例、KCP 多连接测试、多逻辑 Worker 与 scene 分片用例、gateway/game 掉线通知与 scene 离线清理用例、ServiceDirectory 快照与动态发现用例、以及全量补覆盖时新增的 68 个用例：原子/单例/字符串/.env/APP_TYPE/信号/缓冲池/原始 LZ4/DbResult/HTTP 工具/摘要/RPC timer 池/函数特征/PackBuffer/IO 池/枚举契约/门面渲染/Worker 接口）。
- Lua 单元测试：7 files / 42 cases；Lua 集成测试：4 files / 33 cases，全部通过。
- Go 侧：`go test ./...` 全部包通过；`appconst`、`lifecycle`、`module`、`modules/chat`、`modules/mail`、`modules/robot/cases` 补了独立测试，`httpapi` 与 `robot` 补了中间件/注册表/错误分类/参数解码用例。
- 微基准（示例）：
  - `ValidateMessageHeader` ≈ 11.6 ns/op
  - LZ4 压缩 64KB 可压缩数据 ≈ 1.2 GB/s；Gzip ≈ 168 MB/s
  - 路由 Lookup（100 项）≈ 0.86 µs/op
- 宏基准（示例）：
  - ping-pong RTT：64B avg ≈ 44 µs（p50 ≈ 42 µs）
  - 流水线吞吐：64KB payload 可达 ≈ 320 MB/s；32 并发连接 ≈ 4.0 万 req/s

## 约定与注意事项

- 用例文件必须先 `import gb.test.common;`（需要 Lua 驱动时再 `import gb.test.lua;`）；
  Catch2 断言宏不能跨模块导出，因此每个测试 `.cpp` 仍按需 `#include <catch2/...>`（以及各自用到的标准库/第三方头）。
  S2 起项目日志改为 `gb::log::*` 函数模板，不再定义 `CHECK` 宏，直接使用 Catch2 的
  `CHECK` 即可（原 `#ifdef CHECK / #undef CHECK` 写法已全部删除）；
  新增用例统一 `import gb.test.common;`（S9 起不再有 `common/test_common.h`）。
- `RawTcpClient` 用于精确控制字节流（逐字节分片、粘包、畸形包）；`EchoClient` 使用真实
  `MessageStream` 收发。
- `LoopbackServer` 使用真实网络栈与随机空闲端口，每个用例结束后必须 `Stop()`；端口探测存在
  极小概率竞争，`Start()` 内部最多重试 5 次。
- `[macrobench]` 依赖本机回环网络与 CPU 性能，耗时较长（秒级），CI 中可按需单独运行。
- `ThreadPool` 为进程级单例，各用例自行 `Init/Stop`，不依赖 `App`；也可栈上构造并注入独立 `Registry`
  验证指标。`Init(0)` 表示配置关闭（不启动线程），生产由 `thread_pool.<服务名>` 按服务决定。
- Lua 测试脚本在文件顶层调用 `luatest.test(name, fn, { timeout_ms = ... })` 注册用例；
  异步用例可用 `luatest.wait_until(pred, ms, label)` 轮询回调结果，或直接在用例函数内
  使用 `redis.Await` / `pg.Await` / `nats.Await` / `etcd.Await` 协程风格。
- `[lua]` 用例首次运行时懒初始化 main worker 与 Lua 绑定（不启动完整服务器），
  进程退出前由 `luatest::ShutdownEnv()` 关闭中间件连接。
- 历史脚本已归档到 `tests/lua/legacy/` 仅作参考（不参与测试收集，写死的旧口令已改为环境变量占位），
  对应场景由本目录的 Lua 集成测试覆盖。
