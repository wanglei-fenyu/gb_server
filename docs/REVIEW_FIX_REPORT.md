# 代码审查问题修复与验证报告（接续 session-6a326e31）

> 基线：`HEAD ea381a2`；审查报告：`C:\Users\wangl\.opencode\plan\gb_server_审查报告.md`
> 本报告只记录**实际完成并验证**的内容；未完成/未覆盖项在最后一节明确列出。
> 验证环境：本机 Windows（MSVC 19.5，独立构建目录 `build/review-debug`）与远端 186 Linux（`192.168.31.186`，用户 `fys`，Clang 22 构建 `build/Debug`，真实 Redis/PostgreSQL/MongoDB/NATS/etcd）。

## 1. 修复内容

### 1.1 编解码边界（BUG-01/02/03/04/05、DES-04/05/06）

| 项 | 修复 |
|---|---|
| BUG-01 LZ4 负返回当无符号长度 | 重写 `BlockCompressionInputStream`：块解压经 `RawUncompress()` 返回 `CompressionError`，失败（负值/损坏/超限/空块）一律拒绝，`Next` 绝不交付负长度/半截数据；堆只存 `(deadline)` 之类的值条目，不再有指针失效问题 |
| BUG-02 错误/截断当 EOF | `BlockCompressionInputStream`/`GzipInputStream` 显式区分正常 EOF、`Truncated`、`InvalidData`、`LimitExceeded`、`OutputError`，通过 `Error()` 上报；gzip/zlib 的截断、损坏、非法 member 不再作为正常结束；`ExpectAtEnd()` 仅在干净结束时为真 |
| BUG-03 gzip 拼接 member 按 member 重置上限 | 输出上限在 `GzipInputStream` 按**整个流累计**（`total_output_`），跨 member 继续累计；`DecodeCompressedPayload` 复核上限 |
| BUG-04 Skip/BackUp 边界 | `BlockCompressionInputStream`/`GzipInputStream` 用 `_last_size`/`_pos` 严格校验 `BackUp` 范围，越界仅记录并保持原位置；`Skip` 用 `Next`+合法 `BackUp` 实现，不再使用未初始化 size；`ByteCount` 同步回退 |
| BUG-05 RPC msgpack 错误被吞 | `GetMsgData` 改为 `bool`：非压缩按当前读游标精确读 `data_size` 字节；压缩先经 `DecodeCompressedPayload` 完整校验（拒绝截断/损坏/超限/内层长度不符或尾随垃圾）再解析内层 `varint32 len + data`；`MakeRpcHandler`（C++ 与 Lua）与 `MakeNetHandler`、Lua `net.Listen`、`RpcCall::SetCallBack`（C++/Lua）解码失败一律拒绝/报错，绝不以默认构造参数调用业务 handler 或当成功回调；响应解码失败把 `RpcErrorCode::InvalidRequest` 交给调用方 |
| DES-04 RPC protobuf 忽略压缩 / gateway 心跳手写解析 | 新增统一 `detail::ParseProtoPayload`（未压缩零拷贝解析；压缩先完整解压校验）；`MakeRpcHandler` protobuf 参数、`MakeNetHandler` 所有 protobuf 分支、Lua 监听、gateway `Ping` 全部走统一解码，支持压缩且校验一致 |
| DES-05 `GetMsgData` 依赖 `ToString` 切片 | `GetMsgData` 不再使用 `ToString()`，改为按当前读游标精确读取并校验长度；新增 `ReadPayloadBytes` |
| DES-06 块流炸弹 off-by-one/限制失效 | 重写后按当前块容量与剩余总预算做上限判断；LZ4 因容量被钳制而失败时用完整块容量复检以区分“超限”和“损坏”；不再依赖 `CodedInputStream` 总字节限制与流重置的旧模型 |
| MSVC 模块 `if constexpr` 缺陷 | 重构 `MakeRpcHandler` 分派到独立模板函数 `detail::InvokeRpcHandler`（此前 `f(RpcReply, T)` 形态在 MSVC 下会错误实例化被丢弃分支，导致 `tuple<RpcReply,...>` 无默认构造而编译失败） |

新增/扩充测试：
- `tests/unit/buffer/compression_test.cpp`：畸形 LZ4 块/未终止 varint/超单块上限、LZ4 合法流 `BackUp`/`Skip`/`ByteCount`、gzip 截断/损坏、拼接 member 上限累计、`DecodeCompressedPayload` 截断/超限。
- `tests/unit/network/rpc/rpc_function_help_test.cpp`：`GetMsgData` 新游标语义、超长/不足、压缩 RPC 载荷（LZ4/Gzip/Zlib）正常/截断/内层尾随垃圾/长度不符。
- `tests/unit/network/rpc/rpc_decode_reject_test.cpp`（新增）：`MakeNetHandler`/`MakeRpcHandler` 对 gzip 压缩 protobuf、LZ4 压缩 msgpack、损坏/截断/非法类型/长度不符一律不调用 handler。

### 1.2 生命周期与并发（BUG-06/07、DES-07/08/09/11）

| 项 | 修复 |
|---|---|
| BUG-06 异常边界 | `Worker`：`RunWorkerTask` 统一捕获任务异常；`OnCleanup` 异常不逃逸且仍释放等待信号量；关闭时真实排空事件队列以释放回调资源；`EnqueueTask` 在关闭后拒绝（强制入队除外）。`IoWorker::Run` 在 `io_context::run()` 外层循环捕获异常并继续运行剩余 handler，避免单个回调异常 `std::terminate` 整个进程 |
| BUG-07 热重载快照 UAF/泄漏（DES-07） | `NetworkManager` 冻结表改为 `std::atomic<std::shared_ptr<const ...>>`：读端 `load` 局部持有保证生命周期；写时复制发布新快照；`ClearLuaRegistrations` 发布空快照，不再对并发读端在用的表 `delete`；旧快照由最后一个读者释放（消除每次热重载整表泄漏） |
| DES-08 背压滞留已关闭会话 | `SubmitOrBackpressure`/`PauseSession` 拒绝已关闭会话入表；`ResumeBackpressuredSessions` 遍历时丢弃已关闭会话的滞留项与闭包；给会话恢复读前再检查关闭状态 |
| DES-09 跨线程发起 asio 读/写 | `MessageStream::ResumeReceive` 与 `async_send_message` 均 `post` 回所属 `io_context` 执行读/写状态机；`try_start_send` 去掉无锁 `pending_message_count` 检查改为队列空即退出（由 post 保证唤醒）；`get_from_pending_queue` 在锁内检查/交换队列 |
| 路由一致性 | 新增 `Router::ResolveTarget`：一次解析同时给出目标 Worker 下标与执行器（同一实体路由快照），`NetworkManager::Dispatch`（Msg/Request）按此同时选择处理器槽位与投递 Worker，避免两次解析间绑定变化造成“A 槽位处理器投给 B worker” |
| DES-11 `SessionDirectory` 裸指针键 | **未改**（见“未完成”） |
| 定时器 | 重写 `TimerManager`：堆条目只存 `(deadline, id)`，`Timer` 由表独占持有；取消/按 owner 清理立即销毁（回调内则延迟至帧末统一清理）；循环定时器回调内自取消后不再入堆；已取消/陈旧条目按 id 查表丢弃；回调异常隔离；`EnterShutdownMode` 取消未到期定时器、保留本帧已到期项；循环周期 ≤0 时按 1ms 防同帧死循环；删除原 `retired_timers_` 切片容器与错误入堆方式 |

### 1.3 HTTP / TLS / 消息流（DES-02、TLS 发现、发送遗漏唤醒）

| 项 | 修复 |
|---|---|
| DES-02 HTTP 解析走私 | `http-server.cppm` 在保持原实现结构上做严格化：`Content-Length` 仅接受纯十进制（可重复但值必须一致，允许逗号分隔但必须一致）、拒绝符号/非数字/尾随垃圾/溢出；拒绝 CL 与 TE 并存；`Transfer-Encoding` 只接受唯一 `chunked`（大小写无关）；严格 chunk 状态机（十六进制 size、可选扩展、可打印校验、数据后必须 CRLF、`0` 块后 trailer 行 `token: value` 到空行）；payload 总量与分块行/扩展/trailer 受 `max_request_streambuf_size` 约束；已缓冲字节与声明长度不符（多余/不足）拒绝；无 CL/TE 却带 body 拒绝；协议错误/超限返回 400/413 且**写完后关闭连接**；合法请求（含合法 chunked）行为保持 |
| TLS 握手/连接失败清理 | `SslTransport::on_connect` 检查底层 TCP 错误并立即 `close`，不再对失败连接尝试 TLS 握手；`io-listener` 服务端握手失败时显式 `ShutDown()` 会话，避免半开会话长期占用 fd |
| 发送/接收生命周期 | `MessageStream::async_send_message` 仅入队 + `post` 回 IO 线程启动发送；`ResumeReceive` post 回 IO 线程；发送队列空判定不再无锁读计数（消除丢失唤醒竞态）；`Session`/`ByteStream` 的读写状态统一在 IO 域变更 |

### 1.4 安全（SEC-01/02、DES-03/12）

| 项 | 修复 |
|---|---|
| SEC-01 主入口无限流 | Go `login-server` 新增 `rate_limit.go`：有界固定窗口限流器（表满先清理过期，仍满拒绝新 key）；登录 = 对端 IP 30 次/分钟 + 用户名 10 次/分钟；注册 = 对端 IP 10 次/分钟；仅用 TCP 对端地址，不信任 `X-Forwarded-For`；超限 429。`handleLogin`/`handleRegister` 在读取并校验凭据后限流。C++ db HTTP 兜底口限流保持 |
| DES-03 满表 clear 重置 | `FixedWindowLimiter`：加内部互斥锁支持多线程共享；满表先 `PruneLocked` 过期条目，仍满**拒绝新 key**，不再 `clear()`；`Prune/Reset/Size` 加锁 |
| SEC-02 历史 64 位 MD5 兼容 | `PasswordHasher::Verify` 只接受 Argon2id PHC；删除 legacy MD5 分支与 `IsLegacyMd5()`；非 Argon2id 一律 `Failed`（测试工程无历史账号）。旧参数 Argon2id 仍返回 `OkNeedsRehash` |
| DES-12 凭据规则两端对齐 | Go `login` 与 C++ 一致：用户名 3..32（`[A-Za-z0-9_]`），密码 8..128 字节且不含控制字符；更新 Go 验证用例与短密码测试数据 |

### 1.5 启动就绪判定与测试工程（tools / robot）

| 项 | 修复 |
|---|---|
| 就绪判定 | `tools/readiness.py`：`check` 仅当记录 PID 仍存活、身份匹配且端口确由该 PID 监听才算 READY；监听者为其它进程 → BUSY；进程退出 → EXITED；身份不匹配/复用 → 非 READY；系统表不可用 → UNKNOWN（不猜 READY）。Linux `/proc` 归属解析修复（pid 取 `/proc/<pid>/fd` 的祖父目录名 —— 此前恒为 `None`，导致 186 启动后全部 UNKNOWN）。`ensure` 保留全部实例的最新判定（此前重试会丢失 BUSY/UNKNOWN 结果），仅对已退出的自有实例有界重试；BUSY 端口永不停止/重试 |
| 进程身份 | `quick_start.py`：spawn 后把创建时刻身份（Linux starttime / Windows FILETIME）写入 `.pids.json` 的 `process_identity`；`_process_identity` 优先核对创建身份，本进程持有的子进程句柄复核；对升级前无身份的旧 `.pids.json` 记录，额外核对 `/proc/<pid>/cmdline`（或 Windows 进程映像）与记录 exe 后才允许停止（186 旧 10 服务即用此路径成功停止）；修复原半成品中“临时 dict 未写回 entry / `_LOCAL_PROCS` key 不一致 / 缺导入”等问题。`stop` 后可正常停止旧记录；`start -b` 下 10 个进程全部就绪 |
| Go 机器人协议测试增强 | 新增 `go_services/cmd/relaytest`（`make -C go_services build-relaytest` 或 `make build`）：真实登录→网关→echo；手工构造**非规范字段顺序**的 MailSend/ChatMessage 经网关转发后订阅真实 NATS 逐字节比对（证明网关未解码重编码）；压缩中转 MailSend 被丢弃且连接可用；gzip 压缩 ClientMessage 正常回包、畸形 LZ4 帧被拒绝且后续正常；客户端伪造 Echo 回包被丢弃；任何失败非 0 退出。`make -C go_services build` 一并构建 |
| Go 测试 | `go_services/internal/modules/login/rate_limit_test.go`（新增）：窗口放行/拒绝、窗口滚动、满表拒绝新 key 且保留计数、登录/注册 HTTP 429、不同 IP 隔离、凭据规则 |

## 2. 验证结果（实际执行）

### 2.1 本地 Windows（MSVC）
- `cmake --build build/review-debug --target gb_tests`：成功（无错误）。
- `gb_tests.exe '[unit]'`：**475 test cases / 75574 assertions 全通过**（含新增缓存解码/定时器/限流/网关测试）。
- `go test ./internal/...`（go_services）：全包通过（含新增 login 限流用例）。
- `python -m unittest discover -s tests/tools -v`：9 项通过。

### 2.2 远端 186（Clang 22，真实中间件）
- 源码同步后 `cmake --build build/Debug --target gb_tests db_server game_server scene_server gateway_server --parallel 8`：**成功**，5 个目标全部重新链接。
- `./build/Debug/Debug/bin/gb_tests '[unit]' --reporter console`：**475 test cases / 75574 assertions 全通过**。
- 停止旧 10 服务并启动新二进制：`quick_start.py stop` 成功停止旧进程（旧 `.pids.json` 无身份，按映像核对）；`quick_start.py start -b --ready-timeout 25 --retries 1` 启动 10 进程并判定就绪；`status` 10/10 RUNNING；`check` 全部健康（admin healthz/livez/readyz/metrics/version 与 Go `/healthz` `/readyz`）。
- **网关原始字节中转 E2E**（`go_services/bin/relaytest`，对 186 真实环境）：全部 PASS
  - ping/pong、普通 echo（回包 Meta.sequence 正确）
  - MailSend/ChatMessage 非规范字段顺序 body 经网关转发到 NATS：`mail NATS body bytes preserved (62 bytes)`、`chat NATS body bytes preserved (52 bytes)` —— 逐字节一致
  - 压缩 MailSend 被丢弃（未发布 NATS）、随后普通 MailSend 仍转发、ping/pong 正常
  - gzip 压缩 ClientMessage 被类型化路径正确解码并回显（meta.sequence=7）；畸形 LZ4 压缩 ClientMessage 被网关拒绝，随后正常 echo 成功
  - 客户端伪造 `MT_Game_ClientEcho` 被忽略（无响应）
  - 网关日志有 `NetHandler: protobuf decode failed, message rejected (type=40001 ... compress=3)`；网关指标：`gb_gateway_msg_dropped_total{reason="compressed relay unsupported"} 1`、`gb_gateway_msg_dropped_total{reason="not a game link"} 1`、`gb_gateway_forward_total{target="nats"} 3`、`gb_gateway_forward_total{target="tcp_game"} 135`、`gb_gateway_echo_total 135`；网关 error 日志 0 条
- **Go 机器人真实场景**（`robot -config resource/config/robot.yml -login http://127.0.0.1:18500 -cases @player_test_hot -concurrency 5 -duration 20s`）：**PASS** `exec=143 ok=143 fail=0`，覆盖 register/login/connect_gate/heartbeat/client_echo/enter_scene/connect_scene/scene_enter/scene_action/player_data_set/player_data_get（同时验证了 PG/Redis/NATS/etcd 真实链路）
- **HTTP 严格解析 E2E**（`/tmp/e2e_http_strict.py` 对 db_server HTTP 192.168.31.186:20100）：
  - 合法请求 401 正常响应；合法 chunked 请求正常响应
  - CL+TE、冲突 CL、带符号/非数字/尾随垃圾 CL、非 chunked TE、非法 chunk 十六进制、chunk 后缺 CRLF、无 CL/TE 带 body → 全部 400 且连接关闭
  - chunk 大小超限 → 413 且连接关闭
- **登录/注册限流 E2E**（Go login 18500）：短用户名/短密码 → 401；同一用户名连续登录第 11 次触发 429；注册限流触发 429（与之前机器人/relaytest 的请求共享窗口）。
- 网关/服务进程在全部畸形输入与 E2E 后仍存活、健康。
- **最终版二进制重启后复验**（`gateway` 的 Ping 改为统一类型化解码后重新编译、停启全部 10 服务）：`relaytest` 全项 PASS；`robot` 10s 冒烟 `exec=83 ok=83 fail=0`（heartbeat 8/8、client_echo 30/30 等）；HTTP 严格解析与限流 E2E 再次全 PASS；`quick_start.py status` 10/10 RUNNING、`check` 全部健康，进程身份已写入 `.pids.json`（新记录带 `process_identity`）。

## 3. 未完成 / 未覆盖项（如实列出）

| 项 | 状态与说明 |
|---|---|
| Redis 结果语义重构（nil/optional/ToInt/RESP3/断链 flush 重写） | **未实施**。前一会话留下的 `redis-connection*` 半成品存在反向逻辑（正常回调被丢弃、断链 flush 失效），已整组回退到 HEAD（HEAD 在 FailConnect/DisconnectInternal 已 flush 等待者，E2E 实测 route/session 读写正常）。`RedisValue` 已区分 error/nil/string；但 `AsyncGet` 等返回字符串 API 的 nil→空串语义与 `ToInt/ToDouble` 严格类型化、以及 Lua 侧 nil 透传**未改**，属于后续工作 |
| 热重载 Lua 回调保活（旧 Lua 回调闭包持有 `sol::function` 的 state 生命周期） | **部分完成**。冻结表快照改为 `atomic<shared_ptr>`（消除 UAF/泄漏，测试与运行正常）；但 `Worker::ReloadLua` 仍使用 `retired_scripts_`（最多保留 8 代）而非“按代次清理网络/定时器/HTTP 回调 + 回调持有 Script 保活”的完整方案。设备/worker 生命周期方案未完全落地 |
| DES-11 `SessionDirectory` 裸 `Session*` 键 | **未改**（`gateway/core/session/session.cpp`）；现有 Bind/Unbind 清理路径保持原样 |
| 定时器 onwer 代次清理与 Lua 回调保活整合 | `TimerManager::UnRegisterTimersByOwner` 已实现并在 `ReloadLua` 中调用；但 Lua 定时器回调闭包对旧 Script 的保活仍依赖 `retired_scripts_` |
| DES-10 gateway 首包 in-flight 去重 / `Forward` 会话绑定一致性 | **未改** |
| DES-13 文档漂移（AGENTS.md 等） | **未改**（仅更新了 `base/security/README.md` 与 `tests/README.md` 中本次变更相关段落） |
| 缓存/内存类验证（ASan/TSan 实测） | 未做；并发修复以设计与确定性单元测试/E2E 验证为主 |
| Redis/中间件真实故障注入（断链、丢回复）实测 | 本会话未做；单测覆盖既有 Redis 行为（reconnect 测试等）通过 |

## 4. 关键文件清单

C++：
- `cpp_services/base/buffer/buffer-compression.cppm/.cpp`、`buffer-compression-block_wrappers.cpp`、`buffer-gzip.cppm/.cpp`、`buffer-lz4.cppm`
- `cpp_services/runtime/network/network-rpc.cppm`、`network-rpc-function_help.cpp`、`network-manager.cppm/.cpp`、`network-util.cppm`
- `cpp_services/runtime/router/router-facade.cppm`、`router.cpp`
- `cpp_services/base/timer/timer.cppm/.cpp`、`timer-manager.cpp`
- `cpp_services/runtime/worker/worker-core.cpp`
- `cpp_services/component/net/http/http-server.cppm`
- `cpp_services/component/net/stream/stream-message.cpp`、`stream-transport-ssl.cpp`
- `cpp_services/component/net/io/io-listener.cpp`、`io-pool.cpp`
- `cpp_services/base/security/security-password_hasher.cppm/.cpp`、`security-rate_limiter.cppm/.cpp`
- `cpp_services/server/gateway/app/handlers/handlers.cppm/.cpp`、`core/forward/forward.cppm/.cpp`、`server/game/app/tcp_handlers/tcp_handlers.cpp`

Go / Python / 工具：
- `go_services/internal/modules/login/{login.go,rate_limit.go,rate_limit_test.go,login_test.go}`
- `go_services/cmd/relaytest/main.go`、`go_services/Makefile`
- `tools/readiness.py`、`tools/quick_start.py`
- `tests/unit/{buffer/compression_test.cpp,network/rpc/rpc_function_help_test.cpp,network/rpc/rpc_decode_reject_test.cpp,security/password_hasher_test.cpp,security/rate_limiter_test.cpp,server/gateway_module_test.cpp}`
- `tests/tools/test_readiness_and_identity.py`
- `docs/REVIEW_FIX_REPORT.md`

## 5. 在 186 上复跑验证的命令

```bash
cd ~/workspace/gb_server
# 编译（增量）
cmake --build build/Debug --target gb_tests db_server game_server scene_server gateway_server --parallel 8
# 单测
./build/Debug/Debug/bin/gb_tests '[unit]' --reporter console
# Go 工具与测试
make -C go_services build
(cd go_services && go test ./internal/...)
# 停、启（就绪判定走 /proc 归属 + 进程身份）
python3 tools/quick_start.py stop
python3 tools/quick_start.py start -b --delay 0.4 --ready-timeout 25 --retries 1
python3 tools/quick_start.py status && python3 tools/quick_start.py check
# 网关原始字节中转/解码拒绝 E2E
./go_services/bin/relaytest -login http://127.0.0.1:18500 -nats nats://192.168.31.186:4222 -cluster win_dev -u relay_e2e_0001 -p relay_pass_123
# 机器人真实场景
./go_services/bin/robot -config resource/config/robot.yml -login http://127.0.0.1:18500 -cases @player_test_hot -concurrency 5 -duration 20s
# HTTP 严格解析 + 入口限流 E2E
python3 /tmp/e2e_http_strict.py
```

## 6. 后续增量：重新登录（顶号）与会话一致性 + Proto 拆分 + 玩家数据增量存储

该里程碑的设计与验证详见 [`docs/RELOGIN_AND_PLAYER_DATA.md`](RELOGIN_AND_PLAYER_DATA.md) 与
[`docs/PROTO_GUIDE.md`](PROTO_GUIDE.md)。要点：

- proto 按功能域拆为 `resource/proto/{common,auth,session,route,player,game,scene,sidecar}/*.proto`，
  旧单文件 `msg.proto` 已移除；生成脚本递归生成，C++ 按域输出 `cpp_services/protobuf/<domain>/`。
- 重登：`route.pick` 粘性分支也换新 epoch；`AuthLogin` 不再写会话，整链成功后由 `session_activate`
  原子激活（失败按 epoch 回滚路由，旧会话保留）；网关顶号清旧 pending + 周期复核关闭旧连接。
- 玩家数据：glaze BSON 编解码 + 字段级 diff 的 `$set` 增量写；game 侧增加按 player_id 的内存态
  （加载后读直接走内存；无变化不访问 Mongo；有变化只写变化字段；epoch 变化/离线时释放）。

增量验证（186 新二进制，2026-12-31）：
- 本地/远端 `[unit]`：**All tests passed (75671 assertions in 482 test cases)**。
- `relogintest`：**RESULT: PASS**（旧 token 业务消息无回包；gateway 周期复核 `session re-verify invalid ... kicking old connection`；
  game `stale offline ignored`，旧连接关闭后新会话持续可 echo）。
- `relaytest`：**RESULT: PASS**；robot `@player_test_hot` 15s：**exec=113 ok=113 fail=0**；
  `quick_start.py check` 全部 OK，10/10 RUNNING。
- 增量写实测：`player_data_set_total{result="unchanged"}` 增加后 `player_data saved` 日志不增加、无 Mongo 写；
  把 exp 从 3456 改为 5000 时 `updated` 增加且日志出现 `player_data saved ... level=12 exp=5000`（level 未变，
  对应 `$set` 只有 exp）；改回 3456 再次 `updated`。
