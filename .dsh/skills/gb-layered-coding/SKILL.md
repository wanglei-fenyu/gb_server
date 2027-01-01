---
name: gb-layered-coding
description: Use for any code work in the gb_server repository — adding, moving, refactoring, or reviewing C++ modules, runtime/assembly/middleware/component/service code, Lua scripts, tests, or build files. Enforces the layered directory map (L0 base → L5 server), correct module placement, downward-only dependencies checked by tools/check_deps.py, and plain, accurate comments. 在 gb_server 写/改/移动/重构/评审代码或注释时命中：按目录分层、依赖不混乱、注释直白明了。
---

# gb_server 分层编码规则

适用：在 `gb_server` 仓库里新增、移动、重构、评审任何代码、模块、测试、文档或注释时，按本规则执行。
构建/运行/测试命令见 `AGENTS.md`；本 skill 只强调目录分层、依赖方向和注释。

## 0. 硬性底线

- **目录即分层**：模块名前缀必须匹配所在层目录；代码放到对应层，不因“方便”跨层。
- **依赖只能向下**：高层可以 import 低层，低层不得 import 高层；`python tools/check_deps.py --strict` 必须 0 违规。
- **不合规就先改对结构**：不要靠复制代码、抬高类型、绕过检查来掩盖错位。
- **注释直白、准确、有用**：说清做什么、为什么、边界和失败语义；代码/路径/行为变了就同步改注释与文档。
- **移动用 `git mv`**：旧路径文件必须删掉，不允许两份并存；同步更新所有 import、CMake、文档、测试和注释里的路径。

## 1. 分层地图

| 层 | 目录 | 模块前缀 / target | 放什么 | 不能放什么 |
|---|---|---|---|---|
| L0 基础 | `cpp_services/base/` | `gb.base.*` / `gb_base` | 无业务语义的基础能力：日志、配置、安全、定时器、buffer、msgpack、ctrl、observability、misc | 其他第一方模块、业务概念、协议 |
| L1 契约 | `cpp_services/contracts/` | `gb.contracts` / `gb_contracts` | 跨层共享契约：消息类型/清单、subject 规则、RuntimeConfig、APP_TYPE | 实现细节、IO/连接、业务状态 |
| L2 中层 | `cpp_services/component/net/`、`script/`、`middleware/` | `gb.net.*` / `gb.script.*` / `gb.middleware.*` | 通用组件与中间件**原语**：连接池、配置加载、协议客户端、值类型、IO、Lua 执行/沙箱、片归属契约 | 进程级单例/生命周期、启动装配、业务策略；不得依赖 runtime/assembly/server |
| L3 运行时 | `cpp_services/runtime/` | `gb.runtime.*` / `gb_runtime` | 进程级运行时：worker、router、network、http、admin、app 生命周期、进程级单例/共享资源入口（如 `runtime/redis` 的 `RedisRuntime`） | 启动装配胶水（放 assembly）、具体业务（放 server）；不得依赖 assembly/server |
| L4 装配 | `cpp_services/assembly/` | `gb.assembly.*` / `gb_assembly` | 启动/停止装配、中间件初始化顺序、Lua 绑定注册、`register_proto_msg`、proto 适配；唯一允许同时依赖 runtime + middleware + script + proto 的层 | 业务逻辑、长期状态、协议实现本身 |
| L5 业务 | `cpp_services/server/<svc>/core/`、`app/` | `gb.server.<svc>.core` / `.app` / `gb_server_<svc>_core` / `_app` | `core`：业务模型、状态、算法、存储契约；`app`：服务入口、Handler（TCP/NATS/HTTP）、依赖注入、启动钩子 | 跨服务直接 include/调用内部实现；把业务逻辑塞进 assembly/middleware |
| 生成 | `cpp_services/protobuf/` | `gb_proto`（生成代码不套模块规则） | protoc 生成物 + `register_lua/`（按模块声明归属 gb_assembly） | 手改生成文件 |
| 其他 | `script/`、`resource/`、`tools/`、`tests/`、`docs/` | — | 业务 Lua、资源/配置、工具、测试、文档 | 测试代码混入产品目录 |

`go_services/` 是独立 Go 侧：`internal/common`（公共）→ `internal/modules/<name>`（业务）→ `cmd/<name>`（薄入口）；生成 protobuf 平铺在 `go_services/protobuf`（`msgpb`）。

## 2. 新代码放哪：按职责从上往下判定

1. **纯基础能力**、无业务和协议概念 → `base/`（L0）。
2. **跨层共享的数据/契约**（消息类型、配置结构、目录/路由契约）→ `contracts/`（L1）。
3. **可独立复用的协议/连接/池/执行组件** → `component/{net,script,middleware}`（L2）。
4. **进程级单例、生命周期、共享运行时入口、调度机制** → `runtime/`（L3）。
5. **启动/停止顺序、装配、Lua 绑定注册、中间件注入钩子** → `assembly/`（L4）。
6. **业务流程、状态机、算法、持久化接口** → `server/<svc>/core`（L5）。
7. **进程入口、网络 Handler、协议编解码/转发、依赖组装** → `server/<svc>/app`（L5）。

判断口诀：**“能被别的服务独立复用吗？”** 能→L0~L2；**“是进程里唯一的、贯穿启动到停止的吗？”** 是→L3；**“只是把现有东西接起来吗？”** 是→L4；**“只对这个业务有意义吗？”** 是→L5。

示例（之前的真实错位）：

- `RedisConnectionPool` / `RedisConfig` / `LoadRedisConfig` / 命令类型 → `component/middleware/redis/`（L2，原语）。
- `RedisRuntime`（进程级单例 + InitFromConfig/Close + GetConnection）→ `runtime/redis/`（L3，模块 `gb.runtime.redis`，向下依赖 `gb.middleware.redis`）。
- `OnServicesReady` 里初始化、`OnStopEndpoints` 里关闭、Lua `redis.*` 复用该池 → `assembly/`（L4）。
- db 的 `AuthService` / `RouteStore` / `SceneStore`、Handler → `server/db/`（L5）。

## 3. 模块与 CMake 约定

- 接口单元 `.cppm`：`export module <模块名>;`；分片：`export module <模块名> : <分片>;`（文件名 `<模块名>-<分片>.cppm`）。
- 实现单元 `.cpp`：`module <模块名>;`（模块私有，不 `export`）。
- 一个模块只属于一个 target；`.cppm` 的模块前缀决定 target，`gb_targets.cmake` 按 `MODULE_PREFIX` 自动收拢文件 —— **新增/移动文件不要改 CMake 源文件列表**（只有新增 target/改依赖链接时才动 `cpp_services/CMakeLists.txt`）。
- 模块之间只 `import` 模块，不 include 第一方 `.h`；GMF（`module;` 后）只放第三方头、生成 protobuf 头与必要的标准库头。
- 新增层间依赖必须是向下（L 高 → L 低），例如 `gb_runtime` 为用 Redis 池向下链接 `gb_mw_redis`；不得为让低层用高层而反向链接。
- 测试按层放：`tests/unit/<层或组件>/...`（如 runtime 模块测试放 `tests/unit/runtime/`、middleware 放 `tests/unit/middleware/`）；单元测试自动被 glob 收集。
- 分层边界统一由 `python tools/check_deps.py --strict` 检查（模块前缀必须匹配目录 + 禁止低层 import 高层）；`MIGRATION_PLAN.md` 记录历史与目标架构，改规则时同步更新。

## 4. 依赖方向（必须遵守）

允许方向：`L0 base ← L1 contracts ← L2 component ← L3 runtime ← L4 assembly ← L5 server`（箭头表示“被依赖”，即高层可依赖低层）。

- `base` 不依赖任何第一方库。
- `contracts` 只依赖 `base`。
- `component/*`（含 middleware）只依赖 base/contracts/net/script 等 L0~L2，**不得依赖 runtime / assembly / server**。
- `runtime` 可向下依赖 L0~L2（如 `runtime/redis` 用 middleware 的池），**不得依赖 assembly / server**；`runtime` 内各模块按需引用，不反向依赖。
- `assembly` 可以依赖 runtime + 中间件 + script + proto（它负责把中间件注入生命周期和 Lua），但不得依赖 server。
- `server/<svc>/core` 只依赖下层公开接口（base/contracts/net/script/middleware/runtime 中需要的部分），**不依赖 assembly，也不依赖别的服务的 core/app**；`server/<svc>/app` 依赖 assembly/core 及下层。
- 服务间协作走外部协议（NATS/TCP/HTTP/Redis 中的公开数据契约），不共享进程内状态或源码。

如果低层想“用”高层能力：用**契约 + 注入/回调**（如 `ServerAssembly` 钩子、运行时代理），不要把高层类型/头文件下沉进低层来省事。

## 5. 注释规范：直白、明了、跟代码一致

**要写：**

- **文件/模块头**：模块名、所属层/目录、职责一句话、关键约束（线程模型、生命周期、失败语义、依赖方向）；移动或改名后必须改这里的路径/模块名。
- **非显然的约束**：谁调用、回调在哪个线程、原子性/幂等/epoch/顺序要求、返回码含义、所有权与生命周期、失败时是拒绝还是降级、是否允许本地缓存。
- **边界与取舍**：尚未实现、临时方案、已知风险、为什么这样选，直接写清楚（例如“已知边界：scene 离线未校验 epoch”）。
- **中文为主，术语保留英文**（NATS / Redis / epoch / Handler）；关键概念与现有文件保持同一叫法。

**不要写：**

- 复述代码的废话（`i++ // i 加一`、`// 返回结果`）。
- 空洞口号或无法验证的绝对话（“完美”“彻底解决”“唯一正确”）；写事实和条件。
- 过时注释、指向已删除文件/旧模块名的路径、与实现相反的说明。
- 大段流水账；能用一句话说清就不要写一段。

**格式示例：**

```cpp
// cpp_services/runtime/redis/redis.cppm — 进程级 Redis 运行时
// 连接池归 component/middleware/redis（L2），这里只做进程级单例/生命周期/统一取连接。
// 回调运行在共享 IO 线程；需要访问 Worker 状态时由调用方 Post 回去。
```

## 6. 完成前自检清单

- [ ] 新/移文件在正确层目录，模块名前缀与目录一致；旧路径文件已删除（`git mv`），没有两份并用。
- [ ] `python tools/check_deps.py --strict` 输出 **0 违规**；新增的层间链接只向下。
- [ ] grep 旧路径/旧模块名/旧类名，确认 import、CMake、README、AGENTS、文档、测试、注释全部更新。
- [ ] 注释直白准确，文件头、关键约束、边界与实现一致；改了架构规则就同步 `MIGRATION_PLAN.md` / 对应 README / `AGENTS.md`。
- [ ] 重新构建通过；跑相关单测（如 `gb_tests.exe '[unit]'`、`[lua-unit]`；按任务需要验证 186，不擅自破坏 10 服务基线）。
- [ ] 提交说明写清“为什么移动/为什么这样分层”，让后来人一眼看出边界。

## 7. 常用命令

```bash
python tools/check_deps.py --strict      # 分层与依赖方向检查（必须 0 违规）
python tools/check_deps.py               # 只看报告、不因违规失败
# 构建/测试命令见 AGENTS.md（Windows 先 vcvars，再 cmake --build；测试 gb_tests / tests/scripts/run_tests.py）
```
