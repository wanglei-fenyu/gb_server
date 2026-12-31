# C++20 Modules 迁移计划

> 分支：`feat/cxx20-modules`，起点 `main` @ `8cd97f4`。
> 能力基线与改造后的验收清单见 [CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md)。
> 本文是实施约束，不是调研草稿：提交与验收都按第 6 节的阶段推进。

## 1. 目标与非目标

**目标**

- `cpp_services/common` 全量改为命名模块：接口单元 `.cppm`（`export module`）+ 原 `.cpp` 改实现单元，删除第一方公共头文件，不长期维护 `#ifdef` 双路径。
- 4 个服务实现（db / game / gateway / scene）同样模块化：纯逻辑 core 库、运行时 app 库、只含 `main` 的可执行文件，测试改为链接 core 库并 `import`。
- 引入库 target 作为模块与链接边界：模块接口单元和 BMI 只在库 target 编译一次，4 个 server 与 `gb_tests` 共享。
- 消息编号、协议、proto、装配胶水等易变内容移出基础库，只留在契约层/装配层。
- 改造后 [CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md) 中的现有能力全部保留。

**非目标**

- 不把 Conan 管理的第三方库（asio / spdlog / sol2 / glaze / protobuf / hiredis / libpq / mongocxx / cnats / etcd-cpp 等）改造成模块；它们只出现在模块的全局模块片段（GMF）或消费者的 `#include` 中。
- 不修改对外协议、不重命名二进制、不改变 `build/<Config>/<Config>/bin` 产物布局、不改 CLI 与启动脚本。
- 不要求 GCC 作为门禁；Clang 22 + Ninja、MSVC 19.5 + Ninja 必过，GCC 16 作为参考项（其 profile 目前未设置 Ninja，需先补齐再测）。
- 不在本次迁移里重构业务规则。

## 2. 现状审计摘要

| 维度 | 现状 | 判定 |
|---|---|---|
| 构建模型 | 只有 4 个 server 可执行文件 + `gb_tests`；每个 target 用 `collectAllSrcFiles` 把 `cpp_services/common` 与 `cpp_services/protobuf` 全量编入（如 `cpp_services/server/game_server/CMakeLists.txt:15-47`、`tests/CMakeLists.txt:35-82`） | 缺少库边界，无法共享 BMI，先建 target |
| 工具链 | 根 `CMakeLists.txt:1` 要求 CMake 4.2；`cmake/def.cmake:5` 为 C++23；`profiles/clang_debug_pr` 与 `profiles/msvc_debug_pr` 已设置 Ninja；`profiles/gcc_debug_pr` 为 GCC 16 且未设置 Ninja | Clang/MSVC 满足门槛；GCC 补 Ninja 后仅作参考 |
| 模块设施 | 无 `.cppm/.ixx`、无 `FILE_SET CXX_MODULES`、无 `CMAKE_CXX_SCAN_FOR_MODULES`；`cmake/base.cmake` 只收集 `.h/.hpp/.cpp/.cc/.c` | 全部空白，需搭建 |
| 全局宏 | `common/define/define.h` 定义 `_`、`NETWORK_LOG`、`RESOURCE_COUNTER_*` 等并带 asio 别名；`common/log/log.h` 的 `LOG_*`/`CHECK*` 被约 80 个文件使用；`common/log/net_log_help.h` 的 `NET_LOG_*`；`common/msgpack/msgpack.hpp` 的 `REGISTER_PACKER` | 最大障碍，宏不能跨模块导出 |
| 包级循环 | `worker` ↔ `network/rpc`（`network/rpc/executor.h` 引用 `worker/worker_manager.h`，`worker/worker.cpp` 引用 `rpc_call.h`/`executor.h`）；`network/io` ↔ `script`（`network/io/io_service_pool.h` 持有 `ScriptPtr`，`script/register_script.cpp` 引用 `session.h`/`network_manager.h`）；`worker` ↔ `router`（`router.h` 引用 `worker.h`，`worker.h` 引用 `router/service_worker_type.h`） | 模块图必须严格 DAG，先破环 |
| 前向声明 | `app/app.h`、`worker/worker.h`、`msgpack/msgpack.hpp` 等处约 20 余处 | 同一实体声明与定义必须同模块，跨模块的改为 import |
| 第三方类型泄漏接口 | `define.h` 的 `Asio`/`IoService`/`Socket` 别名；`RedisConnectionPool(Asio::io_context&)`、`Script` 的 Lua 状态、消息流类型等直接出现在公共头文件签名 | GMF 可临时承接，但消费方必须自行 include；核心接口优先收口 |
| protobuf | 1 个 `msg.proto` 生成 `cpp_services/protobuf/msg.pb.h`（约 1.3 万行）+ `msg.pb.cc`；`common/script/register_proto_msg.cpp` 与各服务 handlers 使用；单测直接 include `msg.pb.h` | 不进 export 块，不导出 protobuf 类型 |
| 静态注册 | 散见全局注册对象与 `register_*` 函数；`gb_tests` 与各 exe 各自链接全部实现 | 迁移到模块后显式调用，避免静态库剥离丢弃注册 |
| ABI 敏感共享库 | 现有 C++ 产物均为可执行文件，唯一共享库是 C 的 `tools/luasocket`；C++ 服务与 Go 走 NATS/HTTP | 无需保留对外 C++ ABI 头，可彻底替换 |

## 3. 目标架构

### 3.1 分层与依赖方向

```
                gb_base
              /    |     \
        gb_net  gb_script  (第三方)
              \    |      \
            gb_mw_redis/postgres/nats/etcd/mongodb
                   |
               gb_runtime
                   |
               gb_assembly  (register_* / lua 绑定 / proto 适配 / admin)
                   |
        gb_server_<svc>_app -> 可执行文件 main
                   ^
        gb_server_<svc>_core（只依赖 base/net/script/middleware 的公开接口）
```

规则：

- 只能向下依赖；`gb_base` 不得依赖其他第一方库；`gb_runtime` 不得依赖 assembly（可向下依赖 L2 middleware，例如 L3 `runtime/redis` 使用 `gb.middleware.redis`；nats/etcd 仍保持不反向依赖 runtime，经 assembly 注入运行时钩子）；`gb_assembly` 是唯一允许同时依赖 runtime、middleware、script、proto 的库。
- **一个模块只属于一个 target，import 边界等于链接边界**；模块接口单元与实现单元都在所属库 target 内。
- 库内私有头改为模块分区（partition），模块之间不再 include 第一方 `.h`。
- 只有一种合法 `#include "..."`：模块 GMF 中引入第三方头与 `protobuf/msg.pb.h`；第一方头在最终阶段全部删除。

### 3.2 库 target 清单

common 侧 10 个库 + `gb_contracts` + 1 个 proto 生成库：

| target | 类型 | 职责 |
|---|---|---|
| `gb_base` | STATIC | 不依赖第一方的稳定基础能力 |
| `gb_net` | STATIC | 消息流/帧、io 基础、http 基础 |
| `gb_script` | STATIC | Lua 执行、沙箱、热重载 |
| `gb_mw_redis`、`gb_mw_postgres`、`gb_mw_nats`、`gb_mw_etcd`、`gb_mw_mongodb` | STATIC ×5 | 每个中间件独立链接目标，分别携带第三方依赖 |
| `gb_runtime` | STATIC | Worker、路由、RPC、网络管理、IO 池、生命周期、ServerApp 机制 |
| `gb_assembly` | STATIC | 中间件注册、Lua 绑定、proto 适配、admin 服务等装配胶水 |
| `gb_proto` | STATIC（非模块） | `cpp_services/protobuf/msg.pb.cc`，仅提供头文件 + 符号 |
| `gb_contracts` | STATIC | 契约模块 `gb.contracts`：`MessageType`、`MessageCatalog`、`nats_subject`、`RuntimeConfig`、`AppTypes`；只依赖 `gb_base`，可被上层（runtime 等）向下 import |

服务侧每个服务 2 个库（见第 4 节）：`gb_server_<svc>_core`、`gb_server_<svc>_app`。

### 3.3 模块目录（common）

每个模块 = `export module 名称;` 的接口单元（可带 partition）+ 原 `.cpp` 改为 `module 名称;` 的实现单元。

| 库 | 模块 | 主要源文件 |
|---|---|---|
| `gb_contracts` | `gb.contracts` | `cpp_services/contracts/`：`message_type.h`、`message_catalog.*`、`nats_subject.*`、`runtime_config.*`、`app_types.*` |
| `gb_base` | `gb.base.define` | `define/define.h`、`define/def.h`（清理后：平台与编译期常量，不含 asio 别名/日志/计数器宏） |
| | `gb.base.log`、`gb.base.log.net` | `log/log.h`、`log_config.*`、`log/net_log_help.h`；日志/断言宏改为导出函数模板 + `std::source_location` |
| | `gb.base.misc` | `misc/{util_string,endpoint_help,res_path,singleton,atomic,timer_help,md5,snowflake,process_io_context,env_file}` |
| | `gb.base.config` | `misc/{config_value,config_loader,runtime_config}`、`log/log_config.*` 中纯配置部分（实施时确认是否合并） |
| | `gb.base.security` | `security/{credentials,crypto_util,password_hasher,rate_limiter,token}` |
| | `gb.base.buffer` | `buffer/{buffer,buffer_handle,block_wrappers,compressed_stream,gzip_stream,lz4,tran_buf_pool}` |
| | `gb.base.msgpack` | `msgpack/msgpack.*`（`REGISTER_PACKER` 改导出 trait/模板） |
| | `gb.base.timer`、`gb.base.ctrl` | `timer/{timer,timer_manager}`、`ctrl/{shutdown,signal_handler}`；`register_timer` 属 assembly |
| | `gb.base.trace`、`gb.base.metrics` | `observability/{trace,metrics,metrics_facade,metric_*}`；`metric_worker` 若依赖 Worker 则上移 runtime |
| `gb_net` | `gb.net.stream` | `network/message_stream/**`（含 4 种 transport） |
| | `gb.net.io` | `network/io/{session,server,client,listener,kcp_listener,timer_worker,message_meta,buffer_pack}` |
| | `gb.net.http` | `network/http/{server_http,client_http,server_https,client_https,crypto,utility,status_code,json_response,http_coro}` |
| `gb_script` | `gb.script.core` | `script/{script,lua_sandbox,lua_log_source}`、`script/lua_pb_parse.*`（若确认仅用 protobuf 反射；否则上移 assembly） |
| 中间件 | `gb.middleware.redis` | `middleware/redis/{redis_config,redis_config_loader,redis_connection*,redis_pool,redis_value,slice_directory}*` |
| | `gb.middleware.postgres` | `middleware/postgres/{db_config,db_connection,db_pool,db_result,db_value,pg_connection*,pg_connection_group}*` |
| | `gb.middleware.nats` | `middleware/nats/{nats_manager*,nats_shard_dispatch}*`，Worker/路由/定时器改为 `NatsRuntimeHooks` 注入（分片槽位策略留在本模块） |
| | `gb.middleware.etcd` | `middleware/etcd/{etcd_manager*,service_registry,service_directory}*`，Worker 投递改为 `EtcdRuntimeHooks` 注入 |
| | `gb.middleware.mongodb` | `middleware/mongodb/{mongo_config*,mongo_manager}*` |
| `gb_runtime` | `gb.runtime.worker` | `worker/{worker,worker_logic_interface,worker_manager,worker_executor,service_worker_type,sharding,thread_pool,thread_pool_scheduler}` + `script/lua_reload.*`（`service_worker_type` 在 S3 已迁入 `worker/`） |
| | `gb.runtime.router` | `network/router/{router,route_table,lock_free_route_table}` |
| | `gb.runtime.network` | `network/manager/network_manager.*` + `network/rpc/*`（RPC 模板直接调用 `NetworkManager`，不单独拆模块） |
| | `gb.runtime.http` | `network/http/{http_coro.h,client_http.hpp,client_https.hpp,register_http.*}` |
| | `gb.runtime.admin` | `observability/{admin_server,admin_config}.*`（S3 从 assembly 归 runtime） |
| | `gb.runtime.app` | `app/{app,server_assembly,server_app}.*`（ServerApp 去中间件装配，经 `ServerAssembly` 钩子注入） |
| | `gb.runtime.redis` | `runtime/redis/{redis.cppm,redis-runtime.cpp}`：进程级 `gb::RedisRuntime`（由 assembly 按 `redis:` 初始化/关闭，L3 向下依赖 L2 `gb.middleware.redis` 的连接池与命令） |
| `gb_assembly` | `gb.assembly.middleware` | 全部 `middleware/*/register_*`、`middleware/mongodb/lua_bson.*`、`register_redis_internal.h`（`register_nats`/`register_etcd` 的 Worker 胶水归此） |
| | `gb.assembly.script` | `script/register_script.*`、`script/register_proto_msg.cpp`、`timer/register_timer.cpp` |
| | `gb.assembly` | `app/server_assembly_default.*`：`DefaultServerAssembly` + `InstallMiddlewareRuntimeHooks()` |
| `gb_proto` | 无模块 | `cpp_services/protobuf/msg.pb.h/.cc` |

实施顺序上，单个模块内允许先保留少量 partition 来承接私有头，但第一阶段完成后不保留任何对第一方头的 include。

**S1 实际落点与临时归属**（源码不动，因此部分文件暂不按上表归位，S3/S7 解耦后迁回）：

- common 已建 10 个库 target（`gb_base`、`gb_net`、`gb_script`、`gb_mw_redis/postgres/nats/etcd/mongodb`、`gb_runtime`、`gb_assembly`）+ `gb_proto`；4 个服务各建 `gb_server_<svc>_core` / `gb_server_<svc>_app` 共 8 个库 target；5 个可执行文件只保留 `main.cpp`。
- `app/server_app.cpp` 目前直接调用 `NatsManager`、`MongoManager` 等中间件，暂归 `gb_assembly`。
- `network/io/io_service_pool.*`、`script/register_script.*`、`script/lua_reload.*`、`misc/process_io_context.*` 与 Worker/Script/IO 相互引用，暂归 `gb_runtime`（`register_script` 最终目标是 `gb_assembly`）。
- `middleware/nats/nats_shard_dispatch.*` 依赖 Router/Worker，暂随 `gb_mw_nats`。
- 目标依赖中 `gb_net ↔ gb_runtime` 存在静态库环（对应 `io_service_pool.h` 被 net 头文件包含），CMake 对 STATIC 库环路会自动重复归档；S3 解耦后消除。
- 各 target 的精确源文件清单与上述临时归属以 `cpp_services/common/CMakeLists.txt` 注释为准。

**S2 实际落点**（公共接口不再依赖宏）：

- 日志：`log/log.h` 提供 `gb::log::Trace/Debug/Info/Warn/Error/Criti/LogIf/Check`（函数模板 + 显式 `std::source_location::current()` 参数），`log/net_log_help.h` 提供 `netlog::trace/debug/info/warn/error/fatal/check`；`LOG_NAME` → `gb::log::kLoggerName`；`NETWORK_LOG` → `netlog::info`。输出格式、级别、trace 前缀、调用位置字段保持不变。
- 断言：`CHECK*`/`NET_CHECK*` 宏删除；`gb::log::Check`、`netlog::check((a) OP (b), "a OP b")` 替代。测试统一使用 Catch2 `CHECK`，此前 5 个测试文件的 `#undef CHECK` 规避块已删除。
- 定义与计数器：`define.h` 移除 asio/日志依赖与全部函数式宏，资源计数器改为 `gb::ResourceCounter<gb::resource_tag::X>()` 模板（`Inc/Dec/Get`）；asio 适配与别名（`Asio`/`IoService`/`Socket`/`Endpoint` 等）迁到 `network/asio_def.h`，仅真正使用 asio 类型的文件包含它。
- 其他宏：`NAMESPACE_BEGIN/END` → 直接写 `namespace`；`NON_COPYABLE(T)` → 类内显式 `= delete`；`MY_DEBUG_MODE` → `gb::kMyDebugMode`；`asio_bind`/`_(N)` → `std::bind`/`std::placeholders::_N`；`REGISTER_PACKER`/`PACKER_BASE`（msgpack 自定义类型）→ 显式实现 `MsgPackBase::pack/unpack`；`CHRONO_*` → `gb::time_detail::ToSeconds/ToMicroseconds`（`misc/timer_help.h`）；`engine_*` 平台宏（未使用）删除。
- 宏治理暴露的既有测试失效（见 [CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md) S2 行）：修复 `PendingReplyTable::Expire` TTL 边界与 `ServiceDirectory::Stop` 快照清理两个实现问题，并修正 4 处过时测试断言。

**S3 实际落点**（契约外迁、ServerApp 去装配、三组环解除）：

- 新增 `cpp_services/contracts/` 与 `gb_contracts` target（只依赖 `gb_base`）：`message_type.h`、`message_catalog.*`、`nats_subject.*`、`runtime_config.*`（原 `misc/`）、`app_types.*`（原 `app/types.*`）。仓库内第一方 include 统一改为 `contracts/...`；`gb_base` 不再引用契约或上层头，`gb_net`/`gb_script` 也不引用 contracts。
- `Router`/`RouteTable` 接口中的消息编号统一为 `uint32_t`（`SetServiceTypeResolver`、`SetRouteKeySelector`、`SetWorkerIndexSelector`、`GetServiceExecutor` 等），`router.h`/`route_table.h` 不再 include `message_type.h`；`MessageType` 枚举作为协议常量保留在 `contracts/message_type.h` 供服务/测试直接使用；`register_http.h` 仅在实现内部引用 `MT_Http`。
- 破环：
  - `network/router/service_worker_type.h` → `worker/service_worker_type.h`，`worker` 不再 include `network/router/*`（router → worker 单向）。
  - `network/rpc/executor.h` → `worker/worker_executor.h`（`WorkerExecutor`/`GbAsyncExecutor` 本就是 Worker 执行抽象）；`Worker` 的挂起 RPC 表改为 `std::shared_ptr<void>` 类型擦除（`network_manager.cpp`/`rpc_call.cpp` 在 rpc 侧转回 `RpcCall`），`worker.cpp` 不再 include rpc 头（rpc → worker 单向）。
  - `io_service_pool.h/.cpp` 删除未使用的 `script/script.h`/`script/register_script.h` 包含；`io_service_pool.*` 与 `process_io_context.*`（从 `misc/` 移到 `network/io/`）归 `gb_net`，`gb_net` 只链接 `gb_base`，`net ↔ runtime` 静态库环消除。
  - `gb_mw_redis`/`gb_mw_postgres` 仅依赖 `base + net`（`ProcessIoContext` 在 net）；`gb_mw_nats`/`gb_mw_etcd` 仍依赖 `gb_runtime`（分片调度/回调投递直接使用 `WorkerManager`/`WorkerExecutor`），留待 S6 改为注入异步执行器，当前 target 图无环。
- `ServerApp` 去装配：`app/server_assembly.h` 定义 `gb::ServerAssembly` 生命周期钩子（`OnPreInit`/`OnServicesReady`/`OnWorkersStarted`/`OnStopEndpoints`/`OnRelease`/`Registry`）；`server_app.cpp` 归 `gb_runtime`，不再 include 任何 middleware；原中间件代码原样移到 `gb_assembly` 的 `app/server_assembly_default.{h,cpp}`；4 个服务 App 构造函数显式 `SetAssembly(std::make_unique<gb::assembly::DefaultServerAssembly>())`；`ServerApp::Registry()` 委托装配钩子（`GameApp` 的 etcd 负载上报调用方式不变）。
- `observability/admin_server.*`、`admin_config.*` 从 `gb_assembly` 归 `gb_runtime`（只依赖 base/net/runtime）；`script/lua_reload` 与消息清单加载仍在 runtime。
- 与 §5.3 的差异：`io_service_pool` 归 `gb_net` 而非 `gb_runtime`（net 公共头暴露 `IoServicePoolPtr`，放 runtime 会保留环）；`MessageCatalog` 仍由 `ServerApp::BootstrapConfig()` 加载（runtime → contracts，而非上移 assembly）。
- 依赖方向：`base ← contracts / script / net ← runtime ← mw(nats/etcd 临时) ← assembly`，target 级依赖图无环。


**S4 实际落点**（`gb_base` 全模块化，12 个模块）：

- 模块与源码对应：`gb.base.define` ← `define/define.h`；`gb.base.log` ← `log/log.h`；`gb.base.log.net` ← `log/net_log_help.h`；`gb.base.misc` ← `misc/{atomic,singleton,timer_help,util_string,md5.hpp,env_file,res_path,snowflake}.h`；`gb.base.config` ← `misc/{config_loader,config_value}.h`；`gb.base.buffer` ← `buffer/*.h`；`gb.base.ctrl` ← `ctrl/*.h`；`gb.base.msgpack` ← `msgpack/msgpack.hpp`；`gb.base.metrics` ← `observability/{metrics,metrics_facade,metric_group,metric_help,metric_worker,metric_*}.h`；`gb.base.trace` ← `observability/trace.h`；`gb.base.security` ← `security/*.h`；`gb.base.timer` ← `timer/*.h`。
- 每个模块一个接口单元 `.cppm`（`module;` GMF 只含标准库/第三方头 → `export module gb.base.X;` → `export { ... }`），原 `.cpp` 改为模块实现单元（`module gb.base.X;`）；`gb_base` 的 50 个第一方头已删除（`misc/endpoint_help.h` 归 `gb_net`，S9 已随全部第一方头删除）。
- 消费方改造：common 其余 target、4 个服务、`tests/` 共 200 余文件、321 处 `import gb.base.*`；`include` 路径保留（不再用于第一方头）。`tests/unit/network/route_test.cpp` 等适配 `uint32_t` 的用例不变。
- **MSVC 19.52 的 GMF 混合约束与 `gb_base_prelude.h`**（实测结论）：
  - 同一翻译单元先 `import` 了 GMF 含标准库/第三方头的模块、之后再 `#include` 同一头，MSVC 会报 C2572/C2011/C2953（重复默认参数/重复定义）；反之所有文本包含放在 import 之前则正常。
  - `import std;` 方案在本轮被否决：需开启 CMake 4.3 实验开关（`CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` 固定 UUID）并在工程内先构建 `std` 模块；且 `import std;` 与任何后续文本标准库包含（asio/spdlog 等第三方头内部必含）冲突，迁移期无法落地。
  - 因此引入 `cpp_services/common/gb_base_prelude.h`：内容 = 12 个 `.cppm` GMF 的标准库/第三方头并集（含 winsock2/Windows、spdlog、sol、protobuf coded_stream/zero_copy_stream、zlib）。所有含 `import` 的第一方文件都在最前面（模块实现单元放在 `module;` 后的 GMF 里）包含它；之后任何 `#include` 被 include guard 挡掉，不再冲突。**该头是过渡机制，S9 删除第一方头后一并移除**；维护规则：某模块 GMF 新增标准库/第三方头时必须同步加入 prelude（文件头注释已写明）。S9 已删除 `gb_base_prelude.h`，改由各实现单元/普通 TU 的 GMF 同步其所引入模块接口 GMF 头并集（见 S9 实际落点）。
- 另外两处必要调整：`misc.cppm` 中导出在全局命名空间的 `namespace MD5` 改为 `gb::md5`（避免与 OpenSSL `MD5` 符号冲突，仅 8 个调用点改名）；`buffer.cppm` 删除从未有实现、也无人使用的 `SnappyOutputStream` 声明（导出类 vtable 触发 LNK2001，原 include 模式因未 odr-use 而未暴露）。
- 与 §3.3 的差异：`metrics` 与 `trace` 保持两个模块（trace 被 log.net/misc/worker 广泛使用，合并会拉大依赖）；`config`（`ConfigLoader`/`ConfigValue`）单独成模块，与 `misc` 分离；`define.cppm` 的 GMF 仍保留平台头，但不再定义函数式宏。
- 验证（Windows MSVC 19.52 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出挂起/0xC0000374 仍为 S1 记录的既有 Windows 问题）；4 个 server `--help`/`-h` 退出码均为 1；`gb_base` 内已无第一方 `#include`；Clang/Linux 端待验证。
**S5 实际落点**（`gb_net` 4 个模块 + `gb_script` 1 个模块）：

- `gb_net` 拆成 4 个模块（较 §3.3 多一个 `gb.net.base`，用于打破 stream↔io 相互引用并承载 asio 适配层）：
  - `gb.net.base` ← `network/asio_def.h`、`misc/endpoint_help.h/.cpp`（`Asio`/`ec` 命名空间别名与 `IoService`/`Socket`/`Endpoint` 等别名，只依赖 gb.base.define）。
  - `gb.net.stream` ← `network/message_stream/**`（`message_header.h`、`flow_controller`、`byte_stream`、`message_stream`、`transport/{itransport,tcp,ssl,kcp}`，共 6 个实现单元），import `gb.net.base`。
  - `gb.net.io` ← `network/io/{message_meta,buffer_pack,io_service_pool,process_io_context,timer_worker,session,handle_interface,listener,kcp_listener,server,client}`（8 个实现单元），import `gb.net.base`、`gb.net.stream`。
  - `gb.net.http` ← `network/http/{status_code,utility,crypto,json_response,server_http,server_https}`（头文件模板库，无实现单元），import `gb.net.base`。
  - `network/http/client_http.hpp`、`client_https.hpp`、`http_coro.h` 因协程辅助 `http_coro.h` 依赖 `WorkerExecutor`（runtime 层），S5 保留为过渡头（S7 归 `gb.runtime.http`）；`register_http.h/.cpp` 仍属 runtime，仅把 `server_http.hpp` 包含改为 `import gb.net.http`。
- `gb_script` 合并为 1 个模块 `gb.script.core` ← `script/{script,lua_sandbox,lua_log_source,lua_pb_parse}`（4 个实现单元，接口单元 `script/script.cppm`，import `gb.base.buffer`）。§3.3 的 `gb.script.reload` 未在 S5 建立：`script/lua_reload.*` 在 S3 已归 `gb_runtime` 目标，随 S7 runtime 模块化处理；`script/register_script.*` 仍属 assembly/runtime。
- 实现方式与 S4 一致：模块接口单元 GMF 只放该模块头文件显式包含的标准库/第三方头；实现单元 GMF 先 `#include "gb_base_prelude.h"` 再保留原 `#include`，接口单元**不**包含 prelude。消费方 116 个文件改为 `import gb.net.*` / `gb.script.core`（共 141 处 import），30 个旧头删除，`gb_net`/`gb_script` 内不再有第一方 `#include`。
- **MSVC 19.52 新增约束**（实测）：
  - `google/protobuf/message.h` 放进**接口单元** GMF 时，即使模块体为空也会触发 C1001 内部编译器错误。因此 `gb.net.io` 与 `gb.script.core` 接口改为导出前置声明 `export namespace google::protobuf { class Message; }`，完整头在实现单元与消费方 TU 中文本包含（`gb_base_prelude.h` 已包含 `message.h` 与 `zero_copy_stream_impl.h`，prelude 也会在接口 GMF 中引发同一 C1001，故接口 GMF 不引 prelude）。
  - Windows 头会把 `GetMessage`/`SendMessage` 定义成宏，与 protobuf `Reflection::GetMessage` 及测试函数重名；prelude 在 `Windows.h` 之后统一 `#undef GetMessage` / `#undef SendMessage`。
  - 文本头不会跨模块传递：`gb.net.stream`/`gb.net.io` 在自身 GMF 显式包含 `<asio.hpp>`/`<asio/ssl.hpp>`/`<asio/steady_timer.hpp>`（原经 `asio_def.h` 传递）。
  - `<glaze/glaze.hpp>` 未放入 prelude（体积考虑）；`json_response_test.cpp` 直接使用 `glz::read_json`，把 glaze 包含放在 `import gb.net.http` 之前。
- 其他必要调整：`message_header.h` 的 `#define MESSAGE_HEAD_MAGIC` 改为导出常量 `gb::MESSAGE_HEAD_MAGIC`（仓库内无外部使用）；`gb_mw_mongodb` 链接补充 `gb_net`（`mongo_manager.cpp` 通过 `import gb.net.base` 使用 asio）。
- 验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出码受 S1 记录的 Windows 既有不稳定问题影响：runner 偶发 0xC0000374，直跑 3 次中 2 次 rc=0，用例全过）；4 个 server `--help`/`-h` 退出码均为 1；被删除旧头无残留 include；Clang/Linux 端待验证。
**S6 实际落点**（5 个中间件各 1 模块 + 1 接口单元，共 35 个实现单元）：

- 模块与接口单元：`gb.middleware.redis` ← `middleware/redis/redis.cppm`（9 个实现单元：`redis_config_loader`、`redis_connection*` 4 个、`redis_pool`、`redis_value`、`slice_directory`）；`gb.middleware.postgres` ← `middleware/postgres/postgres.cppm`（9 个：`db_config`、`db_pool`、`pg_connection*` 6 个、`pg_connection_group`）；`gb.middleware.nats` ← `middleware/nats/nats.cppm`（7 个：`nats_manager*` 6 个、`nats_shard_dispatch`）；`gb.middleware.etcd` ← `middleware/etcd/etcd.cppm`（7 个：`etcd_manager*` 5 个、`service_directory`、`service_registry`）；`gb.middleware.mongodb` ← `middleware/mongodb/mongodb.cppm`（3 个：`mongo_config`、`mongo_config_loader`、`mongo_manager`）。
- 删除 23 个中间件旧头（redis 6、postgres 7、mongodb 3、nats 3、etcd 4：`etcd_manager.h`/`etcd_manager_internal.h`/`service_registry.h`/`service_directory.h`；`nats_manager.h`/`nats_manager_internal.h`/`nats_shard_dispatch.h`）、35 个源文件改模块实现单元；消费方（common、4 个服务、`tests/`）共 64 个文件、改为 `import gb.middleware.*`；5 个 `gb_mw_*` target 保留（`CXX_MODULES` 携带各自 `.cppm`）。
- **解除中间件对 `gb_runtime` 的依赖（S3 遗留）**：
  - `NatsRuntimeHooks`（`current_worker_index`/`normal_worker_count`/`post_to_worker`/`resolve_worker_index`/`register_timer`/`unregister_timer`）与 `EtcdRuntimeHooks`（`current_poster`/`main_poster`）由模块导出，`Set/Get*RuntimeHooks` 用 `new` 常驻 + `std::atomic` 存储；未注入时按「无 Worker 单测环境」退化为当前下标 0、正常 Worker 数 0、内联投递、不注册超时。
  - `gb_assembly` 新增 `gb::assembly::InstallMiddlewareRuntimeHooks()`（幂等，`DefaultServerAssembly::OnPreInit` 调用），把 `WorkerManager`/`WorkerExecutor`/`NetworkManager::Router`/`TimerManager` 适配为钩子；Lua 测试 runner 无 `ServerApp`，在 `InitMainWorker` 后显式调用同一函数（否则 NATS/etcd 回调会在 IO 线程内联执行，导致 `[lua-integration]` 的 7 个 NATS/etcd 用例超时）。
  - `nats_shard_dispatch` 的 `slots_` 改用模块内常量 `NatsMaxWorkerSlots(65)`，`ResolveShardWorkerIndex` 改接收 `NatsWorkerIndexResolver` 回调；`nats_manager_shard.cpp` 改由 `detail::NormalWorkerCount()` 判断单/多 Worker。`gb_mw_nats`/`gb_mw_etcd` 链接改为 `gb_base gb_net`（移除 `gb_runtime`），target 依赖图无环。
- **MSVC 19.52 模块约束（本轮新增）**：
  - **C7756**：模块导出的类型不能与全局模块（头单元/prelude 文本包含）中的同名前置声明共存。`ServiceRegistry`/`ServiceDirectory` 因此从 `app/server_assembly.h`、`gateway_directory.h` 去掉前置声明；`ServerAssembly::Registry()` / `ServerApp::Registry()` 返回 `void*`，`DefaultServerAssembly::Registry()` 返回 `&registry_`，`GameApp.cpp` 显式 `static_cast<gb::ServiceRegistry*>(Registry())`；`gateway_directory.h` 顶部 `import gb.middleware.etcd;`。
  - **C1117**：接口单元内对 GMF 已完整定义的第三方类型再做前置声明会报「已定义符号」；`etcd.cppm` 删除 `namespace etcd { class ...; }` 前向声明段。
  - **C2027**：接口单元对仅有前置声明的 `google::protobuf::Message` 做非依赖成员调用（`Request<ProtoMsg>` 内 `request.SerializeToString`）会失败；`nats.cppm` 增加 `detail::ProtoSerializeToString<Msg>` 模板包装使成员查找依赖模板参数，`google/protobuf/message.h` 仍不进任何接口单元 GMF（nats 接口单元只导出 `export namespace google::protobuf { class Message; }`）。
  - 装配胶水仍保持 include 模式（`register_*.{h,cpp}`、`register_redis_internal.h`、`lua_bson.{h,cpp}`），S7 归 `gb_assembly.middleware`；其 `worker/worker_manager.h`、`script/register_script.h` 等第一方 include 也留待 S7。
  - `gb_base_prelude.h` 增补中间件 GMF 的第三方头并集（async_simple 4 头、hiredis 2 头、`libpq-fe.h`、`nats/nats.h`、bsoncxx 2 头、etcd 6 头）。
- 测试适配：`nats_shard_dispatch_test.cpp` 的 `gb::kMaxWorkerSlots` → `gb::NatsMaxWorkerSlots`，`ResolveShardWorkerIndex` 调用改为通过 `ResolveShard(router, ...)` 辅助注入真实 `Router::ResolveWorkerIndex`。
- 验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure（Redis/PG/NATS/etcd/Mongo 全部实连通过）；4 个 server `--help` 退出码均为 1；`gb_mw_nats`/`gb_mw_etcd` 依赖仅 `gb_base`/`gb_net`，无环；被删旧头无残留 include（仅保留 S7 待迁移的 `lua_bson.h`）；Clang/Linux 端待验证。

**S7 实际落点**（contracts 1 模块 + runtime 6 模块 + assembly 3 模块，共 10 个接口单元、33 个实现单元，删除 44 个旧头）：

- 模块与接口单元：
  - `gb.contracts` ← `cpp_services/contracts/contracts.cppm`（合并 5 个契约头；4 个实现单元 `app_types.cpp`/`message_catalog.cpp`/`nats_subject.cpp`/`runtime_config.cpp`）；`gb_contracts` 只依赖 `gb_base`，`gb_add_library` 的 `CXX_MODULES` `BASE_DIRS` 增加 `cpp_services/contracts`。
  - `gb.runtime.worker` ← `worker/worker.cppm`（`worker.h`/`worker_manager.h`/`worker_logic_interface.h`/`worker_executor.h`/`service_worker_type.h`/`sharding.h`/`thread_pool.h`/`thread_pool_scheduler.h` + `script/lua_reload.h`；3 个实现单元：`worker.cpp`/`worker_manager.cpp`/`script/lua_reload.cpp`），导出 `gb.base.timer`（`Worker::GetTimerManager` 使用 `TimerManager`）。
  - `gb.runtime.router` ← `network/router/router.cppm`（`router.h`/`route_table.h`/`lock_free_route_table.h`；1 个实现单元 `router.cpp`）。
  - `gb.runtime.network` ← `network/manager/network.cppm`（`network_manager.h` + `network/rpc/{function.hpp,rpc_function.hpp,rpc_coro.h,rpc_function_help.h,rpc_reply.h,rpc_call.h,rpc_timer_pool.h,rpc_threadlocal.h,register_rpc.h}`；6 个实现单元：`network_manager.cpp`/`register_rpc.cpp`/`rpc_call.cpp`/`rpc_function_help.cpp`/`rpc_reply.cpp`/`rpc_timer_pool.cpp`）。`rpc_coro.h` 模板直接调 `NetworkManager::Instance()->Call`，故 rpc 与 `network_manager` 同模块，未单独建 `gb.runtime.rpc`。
  - `gb.runtime.http` ← `network/http/runtime_http.cppm`（`http_coro.h`/`client_http.hpp`/`client_https.hpp`/`register_http.h`；1 个实现单元 `register_http.cpp`），导出 `register_http` 并 import `gb.script.core`。
  - `gb.runtime.admin` ← `observability/admin.cppm`（`admin_config.h`/`admin_server.h`；2 个实现单元 `admin_config.cpp`/`admin_server.cpp`）。
  - `gb.runtime.app` ← `app/runtime_app.cppm`（`app.h`/`server_assembly.h`/`server_app.h`；2 个实现单元 `app.cpp`/`server_app.cpp`）。
  - `gb.assembly.middleware` ← `assembly/assembly_middleware.cppm`（`register_redis.h`/`register_redis_internal.h`/`register_postgresql.h`/`register_mongodb.h`/`lua_bson.h`；10 个实现单元：`register_redis{,_generic,_helpers,_kv,_zset}.cpp`、`register_postgresql.cpp`、`register_mongodb.cpp`、`lua_bson.cpp`、`register_nats.cpp`、`register_etcd.cpp`），导出 `register_redis`/`register_postgresql`/`register_mongodb`/`register_nats`/`register_etcd`/`CloseRedisPool` 等。
  - `gb.assembly.script` ← `assembly/assembly_script.cppm`（`register_script.h`；3 个实现单元：`register_script.cpp`/`register_proto_msg.cpp`/`timer/register_timer.cpp`），导出 `RegisterLuaBindings`/`register_proto_msg`/`register_timer`。
  - `gb.assembly` ← `assembly/assembly.cppm`（`server_assembly_default.h`；1 个实现单元 `server_assembly_default.cpp`），导出 `DefaultServerAssembly` 与 `gb::assembly::InstallMiddlewareRuntimeHooks()`。
  - 源文件物理位置不变：`register_*` 仍在 `middleware/*/`、`script/`、`timer/`，`lua_bson` 仍在 `middleware/mongodb/`；仅编译归属改为 `gb_assembly`（`gb_runtime` 移除 `script/register_script.cpp`）。
- **运行时依赖反转（收口 S6 遗留装配胶水）**：
  - `worker.cpp` 去掉 `script/register_script.h`：`gb.runtime.worker` 新增 `gb::LuaBindingsRegistrar = void(*)(std::shared_ptr<Script>&)` 与 `gb::Set/GetLuaBindingsRegistrar`（`std::atomic` 存储），`Worker::SetupScript` 改调注入的 registrar。
  - `worker_manager.cpp` 去掉 `network/manager/network_manager.h`：`gb.runtime.worker` 新增 `gb::WorkerRecoveredHook` 与 `gb::SetWorkerRecoveredHook`（`std::mutex` 保护），过载恢复改调注入钩子。
  - `script/register_script.cpp` 的 `_lua_` 更名 `RegisterLuaBindings`，删除 8 条 `extern` 声明改为包含对应注册头；`register_etcd.cpp`/`register_nats.cpp` 去掉 `script/register_script.h`。
  - `gb::assembly::InstallMiddlewareRuntimeHooks()` 在原有中间件钩子之外追加 Worker 恢复钩子与 Lua 绑定注册表（`&::RegisterLuaBindings`）；`DefaultServerAssembly` 新增默认构造函数调用它（保证 `App::Init`→`InitMainWorker` 之前注入点已就绪），`OnPreInit` 幂等再调；`tests/lua/lua_runner.cpp` 在 `InitMainWorker` 之前显式调用。
  - `timer/timer_manager.h` 与 `gb.base.timer` 模块中的 `TimerManager` 完全重复且仅 `server_assembly_default.cpp` 引用，已删除；该实现单元改为 `import gb.runtime.worker`（导出 `gb.base.timer`）获得 `TimerManager`。
- **MSVC 19.52 模块约束与修复（本轮新增）**：
  - `google/protobuf/message.h` 即使放入 `network.cppm` 接口 GMF 仍触发 C1001；沿用 S5/S6 方案（接口只导出 `export namespace google::protobuf { class Message; }`），并把唯一对 `Message` 做非依赖成员调用的 `NetFunctionaTraits<sol::function,...>::make` 移到 `network_manager.cpp` 实现单元定义。
  - 接口单元 `if constexpr` 分支顶层的 `using P2 = std::tuple_element_t<2, ArgsTuple>` 会被 MSVC 提前实例化（N<3 时 C2338 tuple index out of bounds）；新增边界安全别名 `tuple_elem_or_void_t<Tuple, I>`（越界返回 `void`）。
  - `runtime_app.cppm`/`network.cppm` 中残留的 `class Worker;`/`class IoServicePool;` 前向声明会使实体归属错误模块（链接期出现 `gb::Worker[gb.runtime.app]` 与 `gb::Worker[gb.runtime.worker]` 不匹配的 LNK2019），已删除。
  - `runtime_http.cppm` 的 GMF 去掉条件宏另一分支的 boost asio/`string_ref` 头（`USE_STANDALONE_ASIO` 由根 `CMakeLists.txt` 全局定义）；`router.cpp` 补 `<mutex>`/`<shared_mutex>`；`worker.cppm` 的钩子声明补 `namespace gb`；`assembly.cppm` 的 `InstallMiddlewareRuntimeHooks` 声明移入 `namespace gb::assembly` 并补 `<string>`。
  - `s7_gen.py` 消费方转换按 basename 匹配会误把 `<spdlog/details/thread_pool.h>` 当作第一方头，已将 S4 已是实现单元的 `log.cpp` 还原。
- 验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出码仍受 S1 记录的 Windows 既有不稳定问题影响：3 次直跑 2 次 rc=0、1 次 rc=127）；`[lua-integration]` 5 脚本 43 case 0 failure；4 个 server `--help` 退出码均为 1；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；`check_cycles.py` 无环（`gb_contracts → gb_base`、`gb_runtime → base/contracts/net/script`、`gb_assembly → 全部`）；被删 44 个旧头无残留 include，`cpp_services/common` 与 `cpp_services/contracts` 下仅剩 `gb_base_prelude.h`；Clang/Linux 端待验证。

**S8 实际落点**（4 个服务 core/app 共 8 个模块，8 个接口单元、35 个实现单元，删除 38 个服务头）：

- 模块与接口单元（每个 core/app 库 target 1 个接口单元，命名 `gb.server.<svc>.core` / `gb.server.<svc>.app`，接口单元放在各服务源码目录，`gb_add_library` 的 `BASE_DIRS` 增加 4 个服务目录）：
  - `gb.server.db.core` ← `db_server/db_core.cppm`（合并 `auth_logic`/`auth_service`/`gateway_directory`/`group_ring`/`pg_catalog`/`pg_cluster`/`player_picker`/`route_store`/`scene_store` 9 个旧头；9 个实现单元）。
  - `gb.server.db.app` ← `db_server/db_app.cppm`（`db_nats_handlers`/`db_shard`/`DbWorkerLogic`/`DbServer` 4 个旧头；3 个实现单元 `DbServer.cpp`/`DbWorkerLogic.cpp`/`db_nats_handlers.cpp`），import `gb.server.db.core`。
  - `gb.server.game.core` ← `game_server/game_core.cppm`（`game_state`/`game_login_service`/`game_protocol`/`game_player_data`；4 个实现单元）。
  - `gb.server.game.app` ← `game_server/game_app.cppm`（`slice_resolver`/`game_nats_handlers`/`game_nats_client`/`game_tcp_handlers`/`game_shard`/`GameWorkerLogic`/`GameApp`；5 个实现单元），import `gb.server.game.core`。
  - `gb.server.gateway.core` ← `gateway_server/gateway_core.cppm`（`game_link_table`/`gateway_route`/`gateway_state`；2 个实现单元）。
  - `gb.server.gateway.app` ← `gateway_server/gateway_app.cppm`（`game_link_manager`/`gateway_handlers`/`gateway_shard`/`game_discovery`/`GatewayWorkerLogic`/`GatewayApp`；5 个实现单元），import `gb.server.gateway.core`。
  - `gb.server.scene.core` ← `scene_server/scene_core.cppm`（`scene_shard`/`slice_worker_table`；2 个实现单元）。
  - `gb.server.scene.app` ← `scene_server/scene_app.cppm`（`scene_handlers`/`SceneWorkerLogic`/`SceneApp`；3 个实现单元），import `gb.server.scene.core`。
- 与 §4 方案的差异与原因：
  - 每个 core/app target 只建 1 个模块，未按 §4 表继续拆成 `.auth`/`.picker` 等子模块：一个 target 内多模块不能减少链接依赖，却增加接口单元与 import 维护成本；模块与链接边界保持 1:1，测试只需 `import gb.server.<svc>.core`。后续若单服务规模变大，再从 `.cppm` 拆 partition 或子模块。
  - `game_discovery.*` 从 `gb_server_gateway_core` 移入 `gb_server_gateway_app`：`GameDiscovery` 持有 `std::shared_ptr<GameLinkManager>`，而 `game_link_manager` 依赖 network/etcd 属 app 层，留在 core 会形成 core↔app 模块环；`game_link_table.h` 纯逻辑留在 core（测试 `gateway_module_test.cpp` 也 import core 使用 `DiffGameLinks`）。
  - `gb_tests` 保持链接 4 个 core 库；8 个服务单测文件（`tests/unit/server/*.cpp` 与 `tests/unit/middleware/db_module_test.cpp`）由 include 改为 `import gb.server.<svc>.core`；`tests/CMakeLists.txt` 删除 4 个服务目录 include 路径。
  - 4 个服务 `main.cpp` 只保留 `#include "gb_base_prelude.h"` + `import gb.base.log;` + `import gb.server.<svc>.app;`；`main.cpp` 仍是普通翻译单元（不是模块），其余第一方 include 清理留待 S9。
- protobuf 类型处理（按 §4 要求显式记录，未静默保留）：
  - 接口单元不引入完整 `google/protobuf/message.h` / `msg.pb.h`：`db_app.cppm`/`gateway_app.cppm` 仅在模块后导出 `export namespace google::protobuf { class Message; }`；服务头中顶层的 pb 类前向声明（`game_protocol.h` 6 个、`game_tcp_handlers.h` 8 个、`game_nats_handlers.h` 1 个、`gateway_handlers.h` 12 个、`scene_handlers.h` 1 个）移入接口单元 GMF（与 `msg.pb.h` 中的定义同属全局模块）。
  - **暂缓清单（技术债）**：`gb.server.game.core` 的 `game_protocol` 导出函数仍在签名中按值/引用使用 6 个 pb 类型（`PlayerLoginReq`/`PlayerLoginResp`/`PlayerLoadResp`/`ClientMessage`/`EchoMessage`/`RouteRequest`），未转 DTO；`msg.pb.h` 只出现在 `game_protocol.cpp` 等实现单元与 `game_module_test.cpp` 的文本包含中。后续需按 §4 在 core 转 DTO 才能彻底去除公共接口的 pb 类型。
- 生成器：`build/tmp/s8_gen.py`（按头文件 include 关系拓扑排序合并；服务头 basename 唯一匹配消费方；顶层 `class X;` pb 前向声明自动移入 GMF）。
- **MSVC 19.52 本轮约束**：服务接口单元的导出类/成员签名引用 `gb.runtime.app`/`gb.middleware.*` 等模块的 asio 相关类型时，若接口 GMF 缺少 `<asio.hpp>`/`<asio/error.hpp>`，会在实例化 `std::error_code<asio::error::basic_errors>` 时报 C2660（`std::_Ensure_adl::make_error_code` 不接受 1 个参数）；8 个服务接口单元 GMF 统一补这两个头后通过（与 S7 `assembly_middleware.cppm` 同因）。
- 验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure；4 个 server `--help` 退出码均为 1；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；38 个被删服务旧头无残留 include；服务模块内无第一方 `#include`（仅实现单元 GMF 的 `gb_base_prelude.h` 与 `msg.pb.h`）；依赖图无环；Clang/Linux 端待验证。

**S9 实际落点**（删除全部第一方 `.h`、旧 include 路径与过渡宏，测试设施模块化）：

- 删除文件：`cpp_services/common/gb_base_prelude.h`（S4 引入的 135 行过渡头）；`tests/common/{test_common,bench_util,config_fixture,echo_client,loopback_server}.h` 与 `tests/lua/lua_runner.h` 共 6 个测试头。删除后 `cpp_services/`、`tests/` 下唯一 `.h` 为 protobuf 生成物 `cpp_services/protobuf/msg.pb.h`。
- 新增 2 个测试模块：
  - `tests/common/test_common.cppm` → `gb.test.common`（合并 5 个测试头，`namespace testutil` 的 `ElapsedMs`/`WaitUntil`/`RandomBytes`/`PatternBytes`/`ProjectRoot`/`MessageHeader`/`ProbeFreeTcpPort`/`RawTcpClient`/`BenchStats`/`Measure`/`ConfigFixture`/`EchoClient`/`ClientRuntime`/`LoopbackServer` 全部导出；`ClientRuntime` 的 `executor_work_guard` 显式补模板参数以适配 MSVC）。
  - `tests/lua/lua_runner.cppm` → `gb.test.lua`（导出 `luatest::{CaseResult, FileResult, EnsureEnv, EnvInitialized, ResetTestGlobals, RunFile, RunDirectory, ShutdownEnv}`），`lua_runner.cpp` 改模块实现单元。
  - `tests/CMakeLists.txt` 删除整个 `target_include_directories` 块，以 `FILE_SET CXX_MODULES` 注册两个 `.cppm`；79 个测试 `.cpp` 去掉本地头 include 改为 `import gb.test.common;` / `import gb.test.lua;`，Catch2 等第三方头仍按需文本包含（Catch2 断言宏不能跨模块导出）。
- include 路径收敛：`cmake/gb_targets.cmake` 的 `gb_add_library` 不再设置任何 `target_include_directories`；4 个服务 core/app 的 CMakeLists 删除自身目录 include；全仓库仅 `gb_proto` 保留 `PUBLIC ${CMAKE_SOURCE_DIR}/cpp_services`，统一写 `#include "protobuf/msg.pb.h"`（`msg.pb.cc` 内部相对包含 `"msg.pb.h"`）。
- **实现单元/普通 TU 的 GMF 同步规则（prelude 删除后的替代策略）**：prelude 删除后 MSVC 对「先 import 再文本包含同头」的冲突（C2572/C2011）依然存在，且问题反向出现——仅由接口单元 GMF 包含、实现单元/消费方 TU 未先文本包含的头（`<future>`、`<concurrentqueue.h>`、`<asio/error.hpp>`、`<async_simple/*>` 等）会引发模板重复实例化与静态函数重定义（C2678/C2129/C2660/C3536）。因此：① 每个实现单元的 GMF include 集合 = 其所属模块接口 GMF 头文件并集；② 每个普通 TU（`tests/**/*.cpp`、4 个 `main.cpp`）的 include 集合 = 其 import 模块传递闭包 GMF 头的并集（生成脚本 `build/tmp/s9_gmf_own.py`、`s9_gmf_tu.py`；4 个 `main.cpp` 仅 `#include <source_location>` + import）。
- Windows 宏与头混用清理：`<asio.hpp>` 传递引入的 `GetMessage`/`SendMessage` 宏会破坏 protobuf `Reflection::GetMessage` 调用（`lua_pb_parse.cpp`）→ 在 GMF 中 `#undef GetMessage` / `#undef SendMessage`；`common/app/app.cpp` 删除裸 `#include <windows.h>`（与 asio 的 winsock2 冲突报 `WinSock.h has already been included`）。
- **`#ifdef` 双路径清除**：`USE_STANDALONE_ASIO` 由根 `CMakeLists.txt` 全局定义、仓库无 boost 依赖，`network/base.cppm`、`http/http.cppm`、`http/runtime_http.cppm`、`rpc/rpc_timer_pool.cpp` 的 boost asio 分支与 `string_view` 旧分支全部删除，统一 standalone asio（`Asio = asio`、`error_code = std::error_code`、`string_view = std::string_view`，timer 显式 `~TimerType()`）；根 `CMakeLists.txt` 移除已无消费者的 `USE_STANDALONE_ASIO` 宏（保留 `ASIO_STANDALONE`）。
- **MSVC 19.52 本轮约束**：模块接口单元内 `inline` 函数里的 `static thread_local` 非平凡析构对象（`nats.cppm` 的 `tlsNats()`/`TLS_Nats`）会被编译成以 C++ 修饰名引用 CRT 的 C 符号 `__tlregdtor`（`?__tlregdtor@@YAHXZ`），5 个可执行文件链接均报 LNK2019（未解析符号个数相同）；将 `tlsNats()` 声明留在接口、定义移入实现单元 `nats_manager.cpp` 后，生成正确的 C 符号引用 `__tlregdtor` 并链接通过。
- 文档：`tests/README.md` 同步测试设施模块名；能力基线追加 S9 行。
- 验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450（65115 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure（用例全部通过，进程退出挂起属 S1 记录的 Windows 既有问题）；`[lua-integration]` 5 脚本 43 case 0 failure；4 个 server `--help` 退出码均为 1；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；`check_cycles.py` 无环；静态检查：`cpp_services`/`tests` 仅剩 `msg.pb.h` 一个 `.h`、`gb_base_prelude` 引用为 0、无第一方引号 include、无 `USE_STANDALONE_ASIO`/boost 分支残留；Clang/Linux 端待验证。

**S9 Linux 实测补充（Clang 22 + libstdc++ + mimalloc，186 机器）**：首次 Linux/Clang 实测暴露了 MSVC 未报但跨编译器必须修的问题，修复提交 `5ac61d2`..`aaaeb41`：

- `std::source_location` 等标准类型在 MSVC 下由其他 std 头传递可见，libstdc++ 不保证：给 74 个使用 `std::source_location` 的文件补 `#include <source_location>`；按「`std::` 类型 → 头文件」扫描补齐 38 个文件共 59 处缺失标准头（`<map>`/`<chrono>`/`<utility>`/`<exception>`/`<limits>` 等）。
- Clang 对模块接口单元比 MSVC 严格：
  - `export import` 必须紧邻 `export module` 之后，不能出现在 `export namespace ...` 等导出声明之后（`nats`/`io`/`network`/`script`/`db_app`/`gateway_app` 6 个接口单元调整顺序）。
  - 同一类型的前向声明只能附着到一个命名模块：原先 6 个模块各自 `export namespace google::protobuf { class Message; }` 在 Clang 报 “declaration attached to named module cannot be attached to other modules”。新增极简模块 `gb.base.proto_fwd`（`common/define/proto_fwd.cppm`）统一持有该前向声明，6 个模块改为 `export import gb.base.proto_fwd;`；同时删除接口单元内与 GMF 头重复的前向声明（`nats.cppm` 的 `__natsConnection` 等 typedef、`script.cppm` 的 `lua_State`、`worker.cppm` 的 `async_simple::Executor`）。
- 两个 mimalloc 暴露的既有堆问题（与模块化无关，但阻塞 Linux 测试）：
  - `tests/unit/network/framing_test.cpp` 用 `std::string` 数据直接构造 `BufferHandle`，`ReadBuffer::Append` 会按 `TranBufPool` 块布局在数据前写引用计数导致堆越界；改用 `TranBufPool::malloc/free` 分配块。
  - `msgpack` Lua 绑定 `unpack` 连续 `lua_push*` 返回值但未调用 `lua_checkstack`（Lua C API 要求压入超过 `LUA_MINSTACK` 前确保栈空间），20 参数用例写越界踩坏 Lua 栈块；在 `unpack_stack_proxy`/`unpack_table` 入口与 `unpack` 返回 `variadic_args` 前补 `lua_checkstack`（并处理 0 返回值的空 `variadic_args`）。
- 静态析构顺序导致的退出崩溃（Linux 暴露、与模块化无关）：`PgConnection`/`RedisConnection` 析构时清零连接 gauge 会写 `gb::metrics::Registry`，而函数局部静态的 `Registry` 可能先于持有连接的静态对象销毁，进程退出时 SIGSEGV（`run_tests.py` 判定失败）。`Registry::Instance()` 改为进程级不析构的堆单例（提交 `aaaeb41`）。
- Linux 验证结果（`--preset conan-debug --fresh`）：
  - 5 个可执行文件构建通过；`[unit]` 450/450（65121 assertions，较 Windows 旧记录多 6 条来自 framing 新增块非空断言）；`[lua-unit]` 7 脚本 48 case 0 failure。
  - `[lua-integration]` 5 脚本 **43 case 0 failure**（使用 186 机器提供的 Mongo 测试账号后，Mongo 10 case 全部通过；其余 Etcd/NATS/PG/Redis 均通过）。
  - Windows MSVC 复验：全量构建通过；`[unit]` 450/450（65121 assertions）；`[lua-unit]` 48 case 0 failure；`[lua-integration]` 43 case 0 failure。

## 4. 服务的模块化方案

4 个服务互不 include（无跨服务头依赖），各自成树：

| 服务 | core 库（纯逻辑，无 HTTP/网络；原 `tests/CMakeLists.txt:66-81` 直接编的 15 个 cpp 全部归这里） | app 库（依赖 runtime/assembly/proto） | exe |
|---|---|---|---|
| db | `gb_server_db_core`：`gb.server.db.auth`（auth_logic、auth_service）、`.picker`（player_picker、group_ring）、`.pg`（pg_catalog、pg_cluster）、`.routing`（gateway_directory、route_store、scene_store） | `gb_server_db_app`：`gb.server.db.app`（DbServer、DbWorkerLogic）、`.handlers`（db_nats_handlers，pb 适配） | `db_server/main.cpp` 只 `main` + `import gb.server.db.app` |
| game | `gb_server_game_core`：`gb.server.game.state`（game_state、game_player_data）、`.protocol`（game_protocol）、`.login`（game_login_service）、`.slice`（slice_resolver） | `gb_server_game_app`：`.app`（GameApp、GameWorkerLogic）、`.net`（game_nats_client、game_nats_handlers、game_tcp_handlers） | 同上 |
| gateway | `gb_server_gateway_core`：`gb.server.gateway.state`（gateway_state）、`.route`（gateway_route）、`.links`（game_link_table）、`.discovery`（game_discovery；`gateway_shard` 归属实施时确认） | `gb_server_gateway_app`：`.app`（GatewayApp、GatewayWorkerLogic、game_link_manager）、`.handlers`（gateway_handlers） | 同上 |
| scene | `gb_server_scene_core`：`gb.server.scene.shard`（scene_shard）、`.slices`（slice_worker_table） | `gb_server_scene_app`：`.app`（SceneApp、SceneWorkerLogic）、`.handlers`（scene_handlers） | 同上 |

规则：

- 服务 core 模块的公开接口只使用自有结构体/标准库/基础模块类型；**不得导出 protobuf 类型**。当前若 `game_protocol.h`/`game_state.h` 等签名直接出现 `msg.pb.h` 类型（`tests/unit/server/game_module_test.cpp` 直接 include 了 `msg.pb.h`），需在 core 转成 DTO，或把该模块显式列入“暂缓（header 路径）”清单并在阶段提交中写明，不能静默保留。
- 与 proto 打交道的转换集中到 `.handlers` / `.net` 适配模块，`msg.pb.h` 只出现在其 GMF。
- 测试切到 import：删除 `tests/CMakeLists.txt` 中直接 `target_sources` 的服务源文件与 4 个服务 include 路径，改为链接 4 个 core 库并 `import` 对应模块；测试断言内容不删减。
- 服务专属消息编号/subject 常量放 `.contracts`（或各自 `.handlers`），服务之间不共享程序内头。
- `main.cpp` 为唯一非模块翻译单元（或后续改为导入小引导模块，不强制）。
- 服务 app 库链接 `gb_assembly` 完成中间件/Lua/proto 注册，不再让 `ServerApp` 隐式装配。

## 5. 必须同步完成的结构性改造

1. **宏治理**（对应能力：日志、断言、指标、资源计数、错误码）
   - `LOG_*`/`CHECK*`/`NET_LOG_*` 改为导出的函数模板 + `std::source_location::current()`，保留级别、模块前缀、调用位置与原有输出格式；`define.h` 中 `_`、`NETWORK_LOG`、`NON_COPYABLE`、`NAMESPACE_BEGIN/END` 改为导出模板或调用方直接写法。
   - `RESOURCE_COUNTER_*`、`REGISTER_PACKER` 改导出模板/trait 或极薄兼容宏头（兼容头只允许在阶段过渡期存在，最终删除）。
2. **契约外迁与 Router 接口**
   - `MessageType` 枚举从 `network/router/router.h`、`route_table.h`、`register_http.h` 的接口中收敛为 `uint32_t`；`MessageCatalog` 随 `resource/config/message_ids.yml` 外迁；`misc/nats_subject.*`、`app/types.*` 移出基础层，`gb_base`/`gb_net` 不再 include。
   - `ServerApp` 对中间件、消息清单、Lua 注册的装配上移 `gb_assembly`。
3. **破环**
   - `network/router/service_worker_type.h` 抽成独立最小模块（`gb.runtime.worker` 内的类型分区或 `gb.runtime.worker.type`），消除 worker↔router 环。
   - `network/rpc/executor.h` 去掉 `worker/worker_manager.h`，改注入 `async_simple::Executor`/回调；`rpc_call` 对 Worker 的反向依赖改为接口或回调。
   - `network/io/io_service_pool.*` 归 `gb_runtime`（`gb.runtime.io`），`gb_net` 不认识 Script。
   - `nats_manager*`、`etcd_manager*` 去掉 Worker/Executor 依赖；分片调度与注册胶水上移 assembly。
4. **第三方类型与 protobuf 的接口策略**
   - 短期：`GB_BASE` 模块在接口单元 GMF 中 include 第三方头，消费者若在签名中使用相应类型需自行 include 同一头（不同编译器对 GMF 类型导出的诊断不同，需要 Clang/MSVC 双端验证）。
   - 长期（本次内完成）：对频繁出现在接口上的 asio 类型（`io_context`、socket 别名）收口为项目自有类型/句柄或前向声明 + PIMPL；`msg.pb.h` 永远不作为接口导出类型。
5. **模块机制**
   - 根 `CMakeLists.txt`：`set(CMAKE_CXX_SCAN_FOR_MODULES ON)`、`cmake_policy(SET CMP0155 NEW)`，继续要求 Ninja。
   - 库 target：`add_library(gb_x STATIC)`；接口单元进 `target_sources(gb_x PUBLIC FILE_SET CXX_MODULES BASE_DIRS <dir> FILES ...)`，实现单元与 partitions 按 CMake 4.2 规则声明；不再使用 `collectAllSrcFiles` 全量收集。
   - 第三方链接（`conan_link_libraries`）按最小依赖分配：每个 target 只链接自己用到的库，尤其 4 个中间件库分离。
   - 模块名全局唯一（`gb.*` 第一方，`gb.server.<svc>.*` 服务），一个模块只在一个 target 内定义。
   - `CMAKE_RUNTIME_OUTPUT_DIRECTORY` 等输出目录、二进制名、conan preset 名保持不变。
6. **静态初始化与注册**
   - 模块导出/导入不保证隐式触达未引用的实现单元，且有静态库剥离风险；所有 `register_*` 保持显式调用（由 app/assembly 引导函数统一调用），不依赖全局构造副作用。单例统一用函数内局部静态。
7. **CI / 缓存约束**（后续脚本化）
   - BMI 绑定编译器/版本/宏/Debug-Release，切换分支或编译器时 `--fresh` 或清理 `build/`；缓存粒度按“接口单元 + BMI + 导入方”。

## 6. 阶段、提交与退出条件

每个阶段一个提交、独立可编译可测，在 `feat/cxx20-modules` 上顺序推进；前一阶段退出条件未满足不进入下一阶段。

| 阶段 | 提交信息 | 内容 | 退出条件 |
|---|---|---|---|
| S0 | `docs: add module migration plan and capability baseline` | 本文件与能力基线（当前提交） | 文档评审通过，Linux 基线已按基线文档记录 |
| S1 | `build: introduce library targets without behavior change` | 只建 target（含 `gb_proto`、`gb_server_*_core/app`）、改 5 个 exe 为链接 target；文件位置与源码不动，仍为 include 模式 | 4 server + `gb_tests` 构建通过，`[unit]`/`[lua-unit]` 与基线一致，产物名与路径不变 |
| S2 | `refactor: remove global macros from public interfaces` | 日志/断言/计数/注册宏模板化，`define.h` 清理 asio 别名/宏 | 全量构建通过，单元测试 / Lua 单测通过，日志字段与级别不退化 |
| S3 | `refactor: extract contracts and break package cycles` | MessageType 改 `uint32_t`、契约外迁、ServerApp 去装配、三组环解除 | 全量构建通过，路由/消息/配置相关单测通过；依赖图检查无环 |
| S4 | `refactor: modularize gb_base` | 按 3.3 表把 base 子模块逐个改 `.cppm` + 实现单元，消费方改 `import`，删对应头 | `gb_base` 无第一方 include；全量测试通过；Clang+MSVC 双端通过 |
| S5 | `refactor: modularize gb_net and gb_script` | `gb_net`、`gb_script` 模块化，收口 io/script 边界 | 同上，网络/脚本/Lua 绑定测试通过 |
| S6 | `refactor: modularize five middleware modules` | 5 个中间件模块 + 5 个 target，装配胶水留 assembly | 中间件单测与 `[lua-unit]`/可用的 `[lua-integration]` 通过 |
| S7 | `refactor: modularize gb_runtime and gb_assembly` | runtime / assembly 模块化，`register_*` 统一由 assembly 显式引导 | 全量测试通过，服务启动链路冒烟通过 |
| S8 | `refactor: modularize four servers and switch tests to import` | 4 个 core/app 库模块化；`main.cpp` 只 import；`gb_tests` 改链接 core 库 + import；处理 core 中的 pb 类型 | 全量测试与基线一致（用例数不降），4 server 可启动 |
| S9 | `chore: delete legacy first-party headers and include paths` | 删除全部第一方 `.h`、旧 include 目录、兼容宏头；仓库内仅 GMF 与第三方头存在 `#include` | 构建通过；静态检查确认无第一方头残留、无 `#ifdef` 双路径 |
| S10 | `build: derive target sources from module declarations` | `gb_targets.cmake` 按源码模块声明自动归属 `.cppm/.cpp`；`gb_add_server` 收敛服务三件套；`tests` 自动收集；删除 `cmake/base.cmake`；业务 CMakeLists 不再出现源文件名 | Windows MSVC 与 Linux Clang 两端 configure/构建/全部测试与 S9 一致；未归属文件被 configure 拦截；新增文件不改 CMake |

## 7. 每阶段验收命令（Linux 主测环境）

```bash
git fetch origin && git switch feat/cxx20-modules && git pull --ff-only
conan install . -pr=profiles/clang_debug_pr --build=missing
cmake --preset conan-debug --fresh
cmake --build --preset conan-debug --parallel
python3 tests/scripts/run_tests.py unit lua-unit
# 有外部中间件环境时再加：
GB_TEST_REDIS_PASSWORD=... GB_TEST_PG_PASSWORD=... python3 tests/scripts/run_tests.py lua-integration
```

- 每个阶段提交前在 Windows 用 `profiles/msvc_debug_pr` 同样跑通（不要求本机可跑集成测试）。
- `--fresh` 或清 `build/` 是模块阶段的强制要求，不跨分支复用旧 BMI/旧缓存。Windows 旧 `build/Debug` 缓存曾出现 `CMAKE_CXX_FLAGS` 为空、丢 `/EHsc` 的情况（异常路径会崩），必须 `cmake --preset conan-debug --fresh` 干净配置。
- 能力保持项逐条对照 [CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md) 第 4 节，未通过不得标记阶段完成。

## 8. 风险与回退

| 风险 | 应对 |
|---|---|
| 编译器在 GMF 导出类型、模块分区、MSVC/Clang 扫描行为上的差异 | 每个阶段双端实测；出问题优先调整接口收口（PIMPL/自有类型），不用 `#ifdef` 双路径掩盖 |
| 某模块因循环依赖无法成模块 | 回到 S3 破环，不把模块合并成大模块绕过；必要时该模块暂缓并写入阶段说明 |
| protobuf 类型在 core 接口中 | 优先转 DTO；确实来不及的列入“暂缓 header 路径”清单，作为明确技术债，不混入模块导出 |
| 静态库剥离注册代码 | `register_*` 显式调用；必要时检查链接 map，禁止仅靠全局构造 |
| 构建/测试耗时或 IDE 体验退化 | 每阶段记录耗时与 BMI 体积；若试点后收益不明显，停在已完成层级不强行推进（并在提交说明中记录数据） |
| 回退 | 每个阶段独立提交；单阶段问题 `git revert` 该提交；整体回退到 `main`（基线提交 `8cd97f4`）即可，基线文档保证能力对比可复现 |

## 9. S10 实际落点：CMake 精简（模块声明驱动自动归属）

**动机**：S9 之后每个 target 需在 CMakeLists 中显式列出全部 `.cppm` / `.cpp`（共 188 行），
新增文件必须改 CMake，维护成本高。

**做法**（`cmake/gb_targets.cmake`）：

- `gb_add_library(<target> MODULE_PREFIX <prefix>)`：扫描 `cpp_services/**/*.{cppm,cpp}`，
  读源码中的 `export module X;` / `module X;`，模块名等于前缀或以「前缀.」开头即归属该 target；
  `.cppm` 进 `PUBLIC FILE_SET CXX_MODULES`（`BASE_DIRS` 统一为 `cpp_services`），`.cpp` 作普通源。
  逃生口保留显式 `SOURCES` / `CXX_MODULES`。
- `gb_add_server(<svc>)`：一次创建 `gb_server_<svc>_core`（链接 `gb_assembly gb_proto`）、
  `gb_server_<svc>_app`（链接 core）、`<svc>_server`（`main.cpp` 显式列出），四个服务
  CMakeLists 缩为 1 行调用。
- `cmake_language(DEFER CALL gb_verify_module_ownership)`：configure 收尾校验——`.cppm` 必须有
  模块声明；每个模块文件必须恰好命中 1 个 target 前缀；`cpp_services` 下无模块声明的 `.cpp`
  必须显式列入 target；否则 `FATAL_ERROR` 并列出文件路径。
- 测试：`tests/CMakeLists.txt` 改为 `GLOB_RECURSE CONFIGURE_DEPENDS` 收集 `*.cpp` / `*.cppm`，
  删除 `collect*` 三连；`cmake/base.cmake` 整文件删除（8 个函数已无调用方），根 `CMakeLists.txt`
  去掉对应 include。
- 依赖声明与 `conan_link_libraries` 不变；`gb_proto`（生成代码 `msg.pb.cc`）仍单独 `add_library`。
- 新增/删除文件会由 `CONFIGURE_DEPENDS` 触发自动重配；仅当已有文件内**修改模块名**时才需手动重跑 configure。

**结果**：显式源文件清单 188 行 → 0；业务 CMake（根 + `cmake/` + contracts + 4 服务 + tests）498 行
（其中 `gb_targets.cmake` 172 行承载发现与校验逻辑）；四个服务 CMakeLists 各 13–31 行（主要是注释）；
新增模块、实现单元与测试文件均无需改 CMake。基线（`8cd97f4`）与当前分支在 186 上的全量构建耗时对比见
[CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md) 第 6、7 节：1151.80 s → 425.83 s（快约 2.7×），
configure 1.97 s → 5.12 s（自动发现的扫描开销）。

**验证（Windows MSVC 19.5 + Ninja，`--preset conan-debug --fresh`）**：configure 与全量构建通过，
5 个可执行文件产物齐全；`[unit]` 450/450（65121 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure；
`[lua-integration]` 5 脚本 43 case 0 failure；负向验证：临时放入无模块声明的 `.cppm` 时 configure 报
`接口单元缺少模块声明` 并失败；增量验证：新增 `gb.base.zztest` 的 `.cppm` / `.cpp` 不改 CMake 直接构建，
Ninja 自动 `Re-running CMake` 并编译通过；Linux Clang 验证见能力基线 S10 行。

## 10. 参考

- 能力基线：[CAPABILITY_BASELINE.md](CAPABILITY_BASELINE.md)
- 架构与测试入口：`docs/ARCHITECTURE.md`、`tests/README.md`、`docs/SCRIPTS.md`
- 构建入口：`CMakeLists.txt`、`cmake/def.cmake`、`cmake/gb_targets.cmake`、`profiles/*`
