# Proto 组织与新增消息指南

> 目录归属表见 [`resource/proto/README.md`](../resource/proto/README.md)；新增消息的完整检查清单见
> [`docs/HOWTO_ADD_MESSAGE_AND_SERVICE.md`](HOWTO_ADD_MESSAGE_AND_SERVICE.md)。本文说明**为什么这样拆**与**怎么改**。

## 为什么按“功能域”拆目录（而不是按“发送方/接收方”）

一个消息的“发送方/接收方”会随链路变化：`PlayerDataGetReq` 是 client→gateway→game 三段传递，
`SessionActivateReq` 是 login→db，`RouteRequest` 被 login/game/gateway 多处使用。
按交互端点拆会导致同一消息在多条链路间搬家、文件归属不稳定。

按**功能域**拆（auth / session / route / player / game / scene / sidecar / common）：
- 一个域的消息、请求/响应/通知放在同一文件，改一个功能只碰一个文件；
- 域内引用简单（通常不需要跨 proto import），跨域公共类型才放 `common/`；
- 生成物路径稳定：C++ 按域输出目录，Go 仍平铺进单一 `msgpb` 包（Go 侧不感知目录）；
- 消息编号与路由规则不在 proto 里，仍以 `resource/config/message_ids.yml` 为唯一事实来源。

### 新增一个 proto 文件

1. 在对应域目录建 `<domain>/<name>.proto`，`syntax = "proto3";`，`package` 留空（沿用全局类名），
   必须带 `option go_package = "gbserver/go_services/protobuf;msgpb";`。
2. **基名全局唯一**（Go 生成物是 `<basename>.pb.go` 平铺）。例如用 `player_login.proto`，不要用 `login.proto`
   与 `auth/` 下已有文件产生歧义。
3. 跑 `resource/proto/proto.sh`（Windows `proto.bat`）；新增/删除文件要同步
   `cpp_services/protobuf/CMakeLists.txt` 的源文件列表。
4. C++ 使用方按域 include：`#include "player/player_data.pb.h"`（include 根 `cpp_services/protobuf`）；
   Go 侧直接 `msgpb.<Type>`，不需要改 import。

### 新增一个消息类型（不新建文件）

1. 在对应域 proto 里加 `message`，跑 `resource/proto/proto.sh`。
2. 更新 `resource/config/message_ids.yml`（编号 + 路由规则）。
3. C++ `cpp_services/contracts/.../*app_types*.cppm` 加 `MT_*`；Go `internal/common/msgids` 加常量与测试映射。
4. 实现接收方 handler / 发送方调用；发版顺序遵循“先兼容两端，再切流量”的常规做法。

## 生成脚本

| 命令 | 作用 |
|---|---|
| `resource/proto/proto.sh` / `proto.bat` | 递归生成 C++（`cpp_services/protobuf/<domain>/`）+ Go（`go_services/protobuf/`） |
| `resource/proto/proto_go.sh` / `proto_go.bat` | 只生成 Go（`--go_opt=paths=import --go_opt=module=gbserver/go_services`） |
| `resource/proto/proto_to_lua.py` | Lua/sol2 绑定：递归注册全部消息/枚举，输出
  `cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp`（模块实现单元，自动归属 `gb_assembly`）；
  Windows 可用 `register_sol.bat`，Linux 用 `register_sol.sh` 或直接 `python3 resource/proto/proto_to_lua.py` |

Lua 绑定生成物放在 `cpp_services/protobuf/register_lua/`：它不属于 `gb_proto`，而是按模块名
`module gb.assembly.script;` 自动归属 `gb_assembly`。改了 proto 后记得重跑生成器，否则 Lua 侧看到的
消息类型/字段会过期。生成器会显式拒绝当前不支持的字段形态（map/group），避免悄悄生成编译不过的代码。

C++ 生成物由 `gb_proto` 静态库编译（`cpp_services/protobuf/CMakeLists.txt`）；Go 生成物在
`go_services/protobuf/`，由 `go.mod` 管理。

## 本次拆分的映射（历史 `msg.proto` → 现目录）

| 原 `msg.proto` 消息 | 现文件 |
|---|---|
| `Ping` / `Pong` | `common/common.proto` |
| `RegisterReq/Resp`、`LoginReq/Resp`、`PlayerLoadReq/Resp` | `auth/auth.proto` |
| `SessionVerifyReq/Resp`、`SessionActivateReq/Resp` | `session/session.proto` |
| `RouteRequest` / `RouteReply` | `route/route.proto` |
| `PlayerLoginReq/Resp` | `player/player_login.proto` |
| `PlayerOfflineNotify` | `player/player_offline.proto` |
| `PlayerDataGetReq/Resp`、`PlayerDataSetReq/Resp` | `player/player_data.proto` |
| `ClientMessage`、`EchoMessage` | `game/game_client.proto` |
| `EnterSceneReq/Resp`、`SliceResolveReq/Resp`、`ScenePresenceRequest/Reply`、`SceneClientMessage`、`SceneReply` | `scene/scene.proto` |
| `MailSend/Resp`、`ChatMessage/Resp` | `sidecar/messaging.proto` |
