# 能力基线（C++20 Modules 迁移前）

> 分支：`feat/cxx20-modules`，基线提交：`8cd97f4`（原 `main`）。
> 对应计划：[MIGRATION_PLAN.md](MIGRATION_PLAN.md)。
> 本文记录“改造前已经存在的能力”和“改造后必须仍然存在的能力”。每个阶段提交后在第 7 节追加验证记录；改造不得降低本文第 4、5 节的任何一项。

## 1. 构建入口与工具链

| 项 | 基线值 | 位置/说明 |
|---|---|---|
| 最低 CMake | 4.2 | `CMakeLists.txt:1` |
| C++ 标准 | C++23（不允许编译器扩展） | `cmake/def.cmake:5-6` |
| 主验证工具链 | Clang 22 + Ninja（Linux）、MSVC 19.5 / VS2026 + Ninja（Windows） | `profiles/clang_debug_pr`、`profiles/msvc_debug_pr` |
| 参考工具链 | GCC 16（Linux） | `profiles/gcc_debug_pr` 当前未设置 Ninja，模块化前需补 `tools.cmake.cmaketoolchain:generator=Ninja`，仅作参考不作门禁 |
| Linux 构建入口 | `./build.sh [venv] [rebuild]` 或 `conan install . -pr=profiles/clang_debug_pr --build=missing` + `cmake --preset conan-debug` + `cmake --build --preset conan-debug --parallel` | `build.sh`、`AGENTS.md` |
| Windows 构建入口 | `conan install . -pr=profiles/msvc_debug_pr --build=missing` + 同上 preset 命令 | `AGENTS.md` |
| 产物目录 | `build/<config>/<config>/bin/<二进制名>`；库目录 `build/<config>/<config>/lib` | 根 `CMakeLists.txt:92-94` |
| 现有构建目标 | 可执行文件 5 个：`db_server`、`game_server`、`gateway_server`、`scene_server`、`gb_tests`；第一方库 target 为 0（仅 `tools/luasocket` 的 C 共享库） | 根 `CMakeLists.txt:100-106`、`cpp_services/server/*/CMakeLists.txt`、`tests/CMakeLists.txt` |
| 现有编译方式 | 5 个可执行文件各自 `collectAllSrcFiles` 全量编译 `cpp_services/common` 与 `cpp_services/protobuf` | 各 server `CMakeLists.txt:15-47`；`tests/CMakeLists.txt:35-82` |
| 测试运行入口 | `python tests/scripts/run_tests.py [all|unit|microbench|macrobench|lua-unit|lua-integration]`（支持多套件、`--bin`、`--extra`） | `tests/scripts/run_tests.py` |
| 测试产物定位 | 自动查找 `build/Debug/Debug/bin/gb_tests[.exe]` 与 `build/Release/Release/bin/gb_tests[.exe]` | `tests/scripts/run_tests.py:32-37` |

## 2. 源码与测试静态清点（基线提交 `8cd97f4`）

| 项 | 数量 | 统计口径 |
|---|---|---|
| `cpp_services/common` 文件 | 257（其中 `.cpp` 113、`.h/.hpp` 144） | `find cpp_services/common -name '*.h' -o -name '*.hpp' -o -name '*.cpp'` |
| `cpp_services/server` 文件 | 75（4 个服务目录合计，含 `main.cpp`） | 同上规则 |
| `tests/` 下 `.cpp` 文件 | 84 | `find tests -name '*.cpp'` |
| `tests/unit` 中 `TEST_CASE(` 定义 | 450（其中单行带 `[unit]` 标签 438） | 静态 grep，正式基线以 `gb_tests --list-tests` 为准 |
| `tests/microbench` | 3 个文件、6 个 `TEST_CASE` | 静态 grep |
| `tests/macrobench` | 1 个文件、3 个 `TEST_CASE` | 静态 grep |
| `tests/lua/unit` Lua 脚本 | 7 | `find tests/lua/unit -name '*.lua'` |
| `tests/lua/integration` Lua 脚本 | 5 | `find tests/lua/integration -name '*.lua'` |
| 测试套件标签 | `[unit]`、`[microbench]`、`[macrobench]`、`[lua-unit]`、`[lua-integration]` | `tests/README.md` |

> 静态统计只用作防倒退参考；首次在 Linux 跑起 `gb_tests --list-tests` 与五套用例后，把实际数字补进第 6 节。

## 3. 当前功能面（按子系统）

- **基础层**：平台/宏定义（`common/define`）、日志与配置（`common/log`）、加密/口令/token/限流（`common/security`）、缓冲与压缩（`common/buffer`：LZ4/Gzip）、msgpack 编解码（`common/msgpack`）、定时器（`common/timer`）、关停与信号（`common/ctrl`）、配置与资源路径（`common/misc`：`config_value`/`config_loader`/`runtime_config`/`res_path`/`env_file`/`snowflake`/`nats_subject` 等）。
- **网络层**：消息流/分包与 4 种传输（`network/message_stream/transport`：tcp/ssl/kcp + itransport）、会话/服务器/客户端/监听（`network/io`）、HTTP 服务/客户端/HTTPS/JSON 响应（`network/http`）、网络管理、RPC（`network/rpc`）、路由与路由表（`network/router`）。
- **脚本层**：Lua 执行、沙箱、日志源、热重载、proto 解析（`common/script`）。
- **中间件**：Redis、PostgreSQL、NATS、ETCD、MongoDB 的连接/池/命令/配置/服务发现（`common/middleware/*`）及对应 Lua 绑定与 `register_*` 装配。
- **运行时**：Worker/分片/线程池（`common/worker`）、`App`/`ServerApp` 生命周期与 CLI（`common/app`）、IO 服务池（`network/io/io_service_pool`）、可观测性（`observability`：metrics/trace、admin HTTP `/healthz` `/metrics` `/version` `/admin/lua/reload`）。
- **服务实现**：
  - `db_server`：注册/登录/会话/登出等 HTTP 接口（`/api/register`、`/api/login`、`/api/session/verify`、`/api/logout`），`gb.db.req` 等 NATS 接口，PostgreSQL 账号数据、Redis 路由/场景位置，多库集群与 migration，玩家选址（组环 + 负载权重）。
  - `game_server`：分片玩家状态、登录链路（Go login → NATS → 分片 → `gb.db.req` 读写玩家/路由 → gateway 选择）、TCP 专线、负载上报。
  - `gateway_server`：客户端接入、路由转发、gateway 状态、game 发现与连接管理。
  - `scene_server`：场景分片、片归属表与场景内玩家管理。

## 4. 必须保持的外部能力契约

改造只允许改变 C++ 内部的组织方式，下列对外能力不得退化：

| 能力 | 基线内容 | 验证方式 |
|---|---|---|
| 二进制与输出路径 | 5 个产物名称及 `build/<Config>/<Config>/bin` 路径不变；`gb_tests` 仍能被 `run_tests.py` 默认路径找到 | 构建后检查产物；跑 `run_tests.py unit` |
| 启动方式与脚本 | `start_all.sh/.bat`、`start_process.sh/.bat`、`quick_start.sh/.bat`、`stop_all.sh/.bat`、`server_panel.sh/.bat`、`build.sh/.bat` 的用法不变 | 启动脚本冒烟；对照 `docs/SCRIPTS.md` |
| 服务 CLI | `-t/--type`、`-r/--resource`、`-i/--instance`、`-g/--group`、`-w/--weight`、`-e/--env` 语义与校验规则不变 | `cpp_services/common/app/server_app.cpp:169-176`；直接运行各 server 验证 |
| 端口与配置 | `port = port_bases[类型] + APP_TYPE * port_stride + (instance - 1)`；`resource/config/config.yml` 字段与 `.env` 键不删不改名；端口冲突检查保留 | `docs/SCRIPTS.md`、`resource/config/config.yml`、启动冒烟 |
| 日志 | `LOG_*` 级别、日志目录 `logs/<服务名>/`、trace 前缀与调用位置、`GB_TEST_LOG_LEVEL` 行为不退化 | 日志相关单测、`tests/lua/unit/log_test.lua`、启动后人工核对一条日志 |
| Admin HTTP | `/healthz`、`/metrics`、`/version`、`/admin/lua/reload` 路径、方法、返回结构和鉴权行为不变 | `cpp_services/common/observability/admin_server.cpp:463-482`；`tests/unit/observability/*`；admin 冒烟 |
| 业务 HTTP（db） | `POST /api/register`、`/api/login`、`/api/session/verify`、`/api/logout`，以及 JSON 响应格式不变 | `cpp_services/server/db_server/CMakeLists.txt:13-14`、`auth_service.*`、`tests/lua/unit` 与 db 冒烟 |
| NATS 接口 | 各服务 subject 命名、队列组、请求/应答与推送语义不变 | `docs/NATS_ROUTING.md`、`tests/lua/integration/nats_test.lua`、`tests/unit/middleware/nats_shard_dispatch_test.cpp` |
| ETCD 服务发现 | 键路径与注册/租约/监听行为不变（如 `/gb/groups/<组号>/<服务>/<实例号>`、`/gb/services/scene/` 等） | `docs/SCRIPTS.md`、`tests/lua/integration/etcd_test.lua`、`tests/unit/middleware/service_registry_test.cpp`、`service_directory_test.cpp` |
| Lua 绑定 | redis/postgres/nats/etcd/mongodb/http/timer/script/proto 的绑定函数、参数与回调约定不变；沙箱与热重载能力不变 | `tests/lua/unit/**`、`tests/lua/integration/**`、`tests/unit/script/*` |
| 消息编号与路由 | `resource/config/message_ids.yml` 加载、校验与 `MessageCatalog` 报错行为不变；消息路由/分片结果不变 | `tests/unit/network/router/message_type_test.cpp`、`message_catalog_test.cpp`、`route_test.cpp`、`route_table_test.cpp` |
| 消息流与协议 | 帧头校验、分片重组、流控、编解码往返语义不变 | `tests/unit/network/protocol_test.cpp`、`framing_test.cpp`、`flow_controller_test.cpp`、`tests/unit/msgpack/*` |
| 生命周期 | 信号处理、优雅关停四阶段顺序、Worker/分片/线程池调度与指标不变 | `tests/unit/ctrl/*`、`tests/unit/worker/*`、`tests/unit/app/*` |
| 可观测指标 | 指标名、标签与聚合口径不变 | `tests/unit/observability/metrics_test.cpp`、`metrics_facade_test.cpp`、`metric_groups_test.cpp` |
| 服务端到端 | 4 个服务使用 `start_all.sh` 拉起后，登录/路由/网关/场景链路可用（含 robot 自测） | `docs/SCRIPTS.md` 第 9 节、`start_robot.sh` |

## 5. 改造后验收清单（逐阶段勾选）

| 编号 | 验收项 | 方法 | 期望 |
|---|---|---|---|
| A1 | 5 个产物同名同路径 | 构建后 `ls build/<Config>/<Config>/bin` | 与基线一致 |
| A2 | 全量构建通过 | Clang 22 + Ninja、MSVC 19.5 + Ninja 各一次 `--fresh` 配置 + 全量构建 | 均成功，无新增 error |
| A3 | 单元测试不降级 | `python3 tests/scripts/run_tests.py unit` | 用例数 ≥ 基线，全部通过 |
| A4 | Lua 单测不降级 | `python3 tests/scripts/run_tests.py lua-unit` | 全部通过 |
| A5 | 集成与基准套件可运行 | 有中间件环境时 `run_tests.py lua-integration`；`microbench`、`macrobench` 可运行 | 行为与基线一致（允许时间波动，不允许失败/崩溃） |
| A6 | 服务可启动 | 4 个 server 用原命令行参数启动，检查监听端口与日志 | 正常启动、可关停 |
| A7 | 外部契约不退化 | 按第 4 节逐项抽查 + 跑对应测试 | 全部符合 |
| A8 | 模块边界达成 | 阶段结束静态检查：库模块接口单元被消费方 `import`，模块内不再 include 第一方 `.h`（最终阶段为零） | 符合阶段说明 |
| A9 | 无 `#ifdef` 双路径 | 检查迁移相关代码 | 无长期并存开关 |
| A10 | 构建质量记录 | 记录每个阶段的全量构建时间、增量构建时间、BMI 体积到第 7 节 | 用于判断是否继续推进下一层 |

## 6. 运行期基线采集（Linux，改造前先跑一次）

```bash
git fetch origin
git switch --track origin/feat/cxx20-modules
conan install . -pr=profiles/clang_debug_pr --build=missing
cmake --preset conan-debug --fresh
/usr/bin/time -f "configure: %e s" cmake --preset conan-debug
/usr/bin/time -f "build: %e s" cmake --build --preset conan-debug --parallel 2>&1 | tee /tmp/gb-baseline-build.log
python3 tests/scripts/run_tests.py unit
python3 tests/scripts/run_tests.py microbench
python3 tests/scripts/run_tests.py macrobench
python3 tests/scripts/run_tests.py lua-unit
# 具备 Redis/PG/NATS/ETCD 环境时：
# GB_TEST_REDIS_PASSWORD=... GB_TEST_PG_PASSWORD=... python3 tests/scripts/run_tests.py lua-integration
./build/Debug/Debug/bin/gb_tests --list-tests | tee /tmp/gb-baseline-tests.txt
```

首次运行后把实测值补入下表（当前为待填）：

| 项 | 基线实测（`8cd97f4`） | 环境 |
|---|---|---|
| 编译器 / CMake / Conan 版本 | Clang 22.1.6（`clang++-22`，libstdc++）/ CMake 4.2.3 / Conan 2.28.1 / Ninja 1.13.0 | 186 机器 Linux（16 vCPU / 31 GB，`-j8`） |
| 全量 configure 耗时 | 1.97 s（当前分支 `2281170` 为 5.12 s） | Linux Clang 22 + Ninja |
| 全量构建耗时 | 1151.80 s / 1436 步（当前分支 `2281170` 为 425.83 s / 622 步，快约 2.7×） | 同上 |
| `gb_tests --list-tests` 用例总数 | 450（静态参考：unit 450 个 TEST_CASE 定义） | 同上 |
| `[unit]` 通过/总数 | 450/450（65121 assertions） | 同上 |
| `[lua-unit]` 通过/总数 | 7 脚本 48 case 0 failure | 同上 |
| `[microbench]` / `[macrobench]` | 未执行 | 同上 |
| `[lua-integration]` | 5 脚本 43 case 0 failure（Mongo 使用 `GB_TEST_MONGO_USER=fys` / `GB_TEST_MONGO_PASSWORD=fengyu`） | 同上 |
| Windows MSVC 19.5 全量构建 | 通过（耗时未单独记录） | Windows |

> 注：部分 `[unit]` 用例在设置 `GB_TEST_*` 环境变量时会额外连接真实中间件（见 `tests/README.md` 与 `tests/unit/middleware/*`）；基线与后续对比必须使用相同的环境变量组合，未开环境时记为条件跳过。

## 7. 阶段验证记录

每次在 `feat/cxx20-modules` 提交后追加一行；未通过 A1–A9 不得进入下一阶段。

| 提交/阶段 | 结果 | 差异/说明 |
|---|---|---|
| S0 基线文档 | 待 S0 提交后填写 Linux 实测基线 | 本文件初版 |
| S1 `build: introduce library targets without behavior change` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件（4 server + `gb_tests`）构建通过；`[unit]` 450/450 通过（58953 assertions，含环境变量未设置时的条件跳过测试）；4 个 server 无参/`--help`/`-h`/未知参数退出码与基线一致（均为 1）；`[lua-unit]` 7 个脚本 48 个 case 全部通过 | 新增 19 个第一方静态库 target（10 common + `gb_proto` + 8 服务库），源码位置与 include 模式未变。**既有问题**：Windows 上 `gb_tests [lua-unit]` 用例全过后进程退出码不稳定（偶发 0xC0000374 或挂起超时）；在基线 `8cd97f4` 独立 worktree 复现（8 次：2 次 0、5 次 0xC0000374、1 次超时），不是 S1 引入，单列跟踪。Linux/GCC 尚未跑。 |
| S2 `refactor: remove global macros from public interfaces` | Windows MSVC 19.5 + Ninja：5 个可执行文件构建通过（`gb_tests.exe` 65115 assertions / 450 cases 全过）；4 个 server `--help` 退出码均为 1；`[lua-unit]` 完整跑完时 7 脚本 / 48 case / 0 failure（退出码仍受 S1 记录的既有 Windows 不稳定问题影响：3 次直跑 1 次 rc=0、2 次 0xC0000374/0xC0000005） | 移除 `LOG_*`/`LOG_IF`/`CHECK*`/`NET_LOG_*`/`NET_CHECK*`/`NETWORK_LOG`/`NAMESPACE_BEGIN/END`/`NON_COPYABLE`/`RESOURCE_COUNTER_*`/`DEF_RESOURCE_COUNTER`/`MY_DEBUG_MODE`/`REGISTER_PACKER`/`PACKER_BASE`/`LOG_NAME`/`asio_bind`/`_(N)`/`CHRONO_*` 等宏；`define.h` 不再包含 asio 与日志头，asio 别名迁至 `network/asio_def.h`。**新暴露的既有缺陷**：S2 删除了 `log.h` 的 `CHECK` 宏后测试改用真正的 Catch2 `CHECK`，暴露 6 个此前从未真正断言的失败（13 条断言）：`PendingReplyTable::Expire` TTL 边界应为 `>=`、`ServiceDirectory::Stop` 未按头文件契约在未 Start 时也清空快照（已修实现）；gateway subject 期望多 `gb.` 前缀、mongo `b_timestamp` 字段顺序、message_catalog 用例缺 `scene`、service_directory 字典序期望（已修测试断言，行为本身符合文档）。Linux/GCC 尚未跑。 |
| S3 `refactor: extract contracts and break package cycles` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help`/无参/`-h` 退出码均为 1；`[lua-unit]` 7 脚本 / 48 case / 0 failure（进程退出码仍受 S1 记录的既有 Windows 不稳定问题影响：runner 1 次 0xC0000374，直跑 4 次 3 次 rc=0、1 次 0xC0000374）；target 依赖图脚本检查无环 | 契约（`message_type.h`/`message_catalog`/`nats_subject`/`runtime_config`/`app_types`）迁至 `cpp_services/contracts` 并新增 `gb_contracts`；Router/RouteTable 接口消息编号改 `uint32_t`；`service_worker_type.h` 与 `worker_executor.h` 迁入 `worker/`，Worker 挂起 RPC 表类型擦除，解除 worker↔router、worker↔rpc；`io_service_pool`/`process_io_context` 归 `gb_net` 且去掉 Script 依赖，解除 net↔runtime 静态库环；`ServerApp` 经 `ServerAssembly` 钩子去装配，4 个服务 App 显式注入 `DefaultServerAssembly`；`admin_server/admin_config` 归 `gb_runtime`。遗留：`gb_mw_nats`/`gb_mw_etcd` 仍依赖 `gb_runtime`（S6 注入执行器），Linux/Clang 未跑。 |
| S4 `refactor: modularize gb_base` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help`/`-h` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出码仍受 S1 记录的既有 Windows 不稳定问题影响：本次 runner 挂起超时被终止，日志显示 48 case 全过）；`gb_base` 内无第一方 `#include` | `gb_base` 拆为 12 个模块（`gb.base.{define,log,log.net,misc,config,buffer,ctrl,msgpack,metrics,trace,security,timer}`），50 个头删除、27 个源文件改模块实现单元、消费方 321 处改 `import`。**新增过渡机制**：`gb_base_prelude.h` 汇总各模块 GMF 的标准库/第三方头，含 `import` 的文件先包含它，规避 MSVC 对"import 之后再文本包含同头"的 C2572/C2011 报错（`import std;` 因 CMake 4.3 实验开关与第三方头混用冲突未采用）；S9 删除。`namespace MD5` 改名 `gb::md5`；删除无实现且未使用的 `SnappyOutputStream` 声明。Clang/Linux 未跑。 |
| S5 `refactor: modularize gb_net and gb_script` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help`/`-h` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出码受 S1 记录的 Windows 既有不稳定问题影响：runner 偶发 0xC0000374，直跑 3 次中 2 次 rc=0，用例全过）；`gb_net`/`gb_script` 内无第一方 `#include`，被删头无残留引用 | `gb_net` 拆 4 个模块（`gb.net.base`/`gb.net.stream`/`gb.net.io`/`gb.net.http`，30 个旧头删除、14 个源文件改实现单元），`gb_script` 合并为 `gb.script.core`（4 个实现单元），消费方 116 个文件改 `import`（141 处）。**新增约束**：MSVC 19.52 下 `google/protobuf/message.h` 不能进接口单元 GMF（C1001），接口改为导出前置声明并在实现单元/消费方文本包含；prelude 不用于接口 GMF，并在 `Windows.h` 后 `#undef GetMessage`/`SendMessage`；stream/io 在 GMF 显式包含 asio 头；`client_http.hpp`/`client_https.hpp`/`http_coro.h` 因依赖 Worker 留待 S7；`MESSAGE_HEAD_MAGIC` 改 `gb::MESSAGE_HEAD_MAGIC`；`gb_mw_mongodb` 链接补 `gb_net`。Clang/Linux 未跑。 |
| S6 `refactor: modularize five middleware modules` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure（Redis/PG/NATS/etcd/Mongo 实连全部通过）；`gb_mw_nats`/`gb_mw_etcd` 依赖仅 `gb_base`/`gb_net`，依赖图无环；被删旧头无残留 include | 新增 5 个中间件模块（`gb.middleware.{redis,postgres,nats,etcd,mongodb}`，5 个接口单元 + 35 个实现单元），删除 23 个旧头，64 个消费方文件改 `import`。S3 遗留的 `gb_mw_nats`/`gb_mw_etcd` → `gb_runtime` 依赖通过 `NatsRuntimeHooks`/`EtcdRuntimeHooks` 注入解除（`gb_assembly::InstallMiddlewareRuntimeHooks()`，`DefaultServerAssembly::OnPreInit` 与 Lua 测试 runner 均调用）。**新增约束**：MSVC 19.52 下模块导出类型不得与全局模块前置声明共存（C7756）→ `Registry()` 改返回 `void*`、`ServiceDirectory` 前向声明移出；接口单元不能对 GMF 已完整定义的第三方类型再前置声明（C1117）；接口单元不能对仅有前置声明的 protobuf `Message` 做非依赖成员调用（C2027）→ 模板包装。装配胶水（`register_*`、`lua_bson`）留待 S7。Clang/Linux 未跑。 |
| S7 `refactor: modularize gb_runtime and gb_assembly` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure（进程退出码受 S1 记录的 Windows 既有不稳定问题影响：3 次直跑 2 次 rc=0、1 次 rc=127）；`[lua-integration]` 5 脚本 43 case 0 failure；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；被删旧头无残留 include、common/contracts 仅剩 `gb_base_prelude.h`；`check_cycles.py` 无环；Clang/Linux 尚未跑 | 新增 10 个模块（`gb.contracts`；`gb.runtime.{worker,router,network,http,admin,app}`；`gb.assembly.middleware`/`gb.assembly.script`/`gb.assembly`），10 个接口单元 + 33 个实现单元，删除 44 个旧头（contracts 5 + common 39），58 个消费方文件改 `import`。`register_*`/`lua_bson` 归 `gb_assembly`（源文件位置不变）；`timer/timer_manager.h` 因与 `gb.base.timer` 重复删除。运行时依赖反转：`gb::SetLuaBindingsRegistrar`（`_lua_` 更名 `RegisterLuaBindings`）、`gb::SetWorkerRecoveredHook` 由 `InstallMiddlewareRuntimeHooks()` 注入，`DefaultServerAssembly` 构造即安装，Lua runner 在 `InitMainWorker` 前显式调用。**新增 MSVC 约束**：接口单元 `if constexpr` 分支顶层 `using std::tuple_element_t` 会被提前实例化（C2338）→ `tuple_elem_or_void_t` 边界安全别名；跨模块重复前向声明（`Worker`/`IoServicePool`）导致符号归属错模块 LNK2019；`message.h` 进接口 GMF 仍 C1001 → `NetFunctionaTraits<sol::function>::make` 移至实现单元；GMF 去宏化后需移除未启用分支的 boost/asio 头。Clang/Linux 未跑。 |
| S8 `refactor: modularize four servers and switch tests to import` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；38 个被删服务旧头无残留 include，服务模块内无第一方 `#include`（仅实现单元 GMF 的 prelude 与 `msg.pb.h`）；依赖图无环；Clang/Linux 尚未跑 | 新增 8 个服务模块（`gb.server.{db,game,gateway,scene}.{core,app}`，8 个接口单元 + 35 个实现单元），删除 38 个服务旧头，13 个消费方文件改 `import`（4 个 `main.cpp` 只 import app 模块，8 个服务单测文件改 import core 模块并移除 tests 的 4 个服务 include 路径）。`game_discovery.*` 由 gateway core 迁至 gateway app 以消除 core↔app 环；每 target 1 个模块（较 §4 子模块方案合并，已写入阶段说明）。**pb 处理**：接口单元只做全局模块前向声明（`google::protobuf::Message` 与 pb 消息类），`msg.pb.h` 仅在实现单元/单测 GMF 文本包含；`game_protocol` 导出签名中的 6 个 pb 类型**未转 DTO，列入暂缓清单**。**新增 MSVC 约束**：服务接口单元引用 runtime/middleware 的 asio 类型时，接口 GMF 必须包含 `<asio.hpp>`/`<asio/error.hpp>`，否则实例化 `std::error_code<asio::error::basic_errors>` 报 C2660。Clang/Linux 未跑。 |
| S9 `chore: delete legacy first-party headers and include paths` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65115 assertions）；4 个 server `--help` 退出码均为 1；`[lua-unit]` 7 脚本 48 case 0 failure（用例全过，进程退出挂起属 S1 记录的 Windows 既有问题，用例输出已完整）；`[lua-integration]` 5 脚本 43 case 0 failure；`python tools/quick_start.py start` 10 实例全部就绪、`stop` 正常；`check_cycles.py` 无环；静态检查：`cpp_services`/`tests` 仅剩 `msg.pb.h` 一个 `.h`、`gb_base_prelude` 引用 0、无第一方引号 include、无 `USE_STANDALONE_ASIO`/boost 分支；Clang/Linux 尚未跑 | 删除 `gb_base_prelude.h` 与 6 个测试头（`tests/common/{test_common,bench_util,config_fixture,echo_client,loopback_server}.h`、`tests/lua/lua_runner.h`）；新增 `gb.test.common`/`gb.test.lua` 两个测试模块（2 个 `.cppm` + `lua_runner.cpp` 改实现单元），79 个测试 `.cpp` 改 `import`；删除全部 `target_include_directories`（仅 `gb_proto` 保留 `cpp_services` 以支持 `#include "protobuf/msg.pb.h"`）；清除 `USE_STANDALONE_ASIO`/boost 双路径并移除该全局宏（保留 `ASIO_STANDALONE`）；Windows 头宏处置（`#undef GetMessage`/`SendMessage`、删 `app.cpp` 裸 `windows.h`）。**新增 MSVC 约束**：prelude 删除后各实现单元/普通 TU 的 GMF 需同步所引入模块接口 GMF 头并集（否则 C2678/C2129/C2660/C3536）；接口单元 `inline` 函数内 `static thread_local` 非平凡析构对象会以 C++ 修饰名引用 `__tlregdtor` 导致 LNK2019，`tlsNats()` 定义移入 `nats_manager.cpp` 解决。Clang/Linux 已补测，见下一行。 |
| S9-Linux 验证（`5ac61d2`..`aaaeb41`） | Linux Clang 22.1.6 + libstdc++ + mimalloc + Ninja（`--preset conan-debug --fresh`）：5 个可执行文件构建通过；`[unit]` 450/450 通过（65121 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure（使用 186 机器提供的 Mongo 测试账号后 Mongo 10 case 全过）；Windows MSVC 复验构建通过、`[unit]` 450/450（65121 assertions）、`[lua-unit]` 48 case 0 failure、`[lua-integration]` 43 case 0 failure | 跨编译器修复：补 74 处 `<source_location>` 与 38 文件 59 处标准头；6 个接口单元 `export import` 前置；新增 `gb.base.proto_fwd` 集中 protobuf `Message` 前向声明（Clang 不允许同一类型附着到多个模块）；删除与 GMF 头重复的 `nats`/`lua_State`/`Executor` 前向声明；`framing_test` 改用 `TranBufPool` 块构造 `BufferHandle`；msgpack Lua `unpack` 补 `lua_checkstack` 修复 20 参数堆越界；`Registry::Instance()` 改为不析构堆单例，修复进程退出时 `PgConnection`/`RedisConnection` 析构写已销毁 metrics 单例导致的 SIGSEGV。 |
| S10 `build: derive target sources from module declarations` | Windows MSVC 19.5 + Ninja（`--preset conan-debug --fresh`）：configure 与全量构建通过，5 个可执行文件齐全；`[unit]` 450/450（65121 assertions）；`[lua-unit]` 7 脚本 48 case 0 failure；`[lua-integration]` 5 脚本 43 case 0 failure；负向校验：临时加入无模块声明的 `.cppm` 时 configure 报 `接口单元缺少模块声明` 并失败（删除后恢复）；增量校验：新增 `gb.base.zztest` 的 `.cppm/.cpp` 不改 CMake，构建自动 `Re-running CMake` 并编译通过 | CMake 精简（机制见 MIGRATION_PLAN §9）：`cmake/gb_targets.cmake` 新增模块声明自动发现（`MODULE_PREFIX`）、`gb_add_server`、configure 收尾归属校验；`cpp_services/common`、`contracts`、4 个服务、`tests` 的 CMakeLists 去掉全部源文件清单；`gb_proto`（生成代码）仍单独 `add_library`；删除 `cmake/base.cmake`（166 行）；显式源文件行 188 → 0。C++ 源码零改动。Linux Clang 22.1.6 + libstdc++ + mimalloc + Ninja（`--preset conan-debug --fresh`）复验：configure 与 622 步全量构建通过，`[unit]` 450/450（65121 assertions）、`[lua-unit]` 7 脚本 48 case 0 failure、`[lua-integration]` 5 脚本 43 case 0 failure 全部通过。 |
| 编译耗时对比（`8cd97f4` → `2281170`） | 同机同预设 `--fresh` 全量构建：基线 1151.80 s（1436 步）→ 当前 425.83 s（622 步），快约 2.7×（-63.0%，省 726 s）；configure 1.97 s → 5.12 s；两次均 0 error，5 个可执行文件齐全 | 186 机器 Linux Clang 22.1.6 + Ninja 1.13.0（`-j8`），两提交各用独立 worktree，conan 依赖缓存预热后计时（conan install 不计入）。步数减少主因：头文件模式下公共源码在各 target 重复编译（1436 步），模块化后公共库只编译一次并由 BMI 复用（622 步）；S10 的自动发现使 configure +3 s，编译耗时不受影响（编译单元与标志完全一致）。 |
