# resource/proto — 线协议定义（按功能域分目录）

所有消息共用空 proto 包（C++ 类位于全局命名空间）与同一个 Go 包
`gbserver/go_services/protobuf;msgpb`。**按功能域拆分文件/目录**，文件内按
“一对请求/响应 + 相关通知”聚合；这样目录归属清晰、生成物边界稳定，也避免
按“谁发给谁”拆时一个消息被多条链路引用而到处搬家。

## 目录

| 目录/文件 | 归属 | 内容 |
|---|---|---|
| `common/common.proto` | 协议层公共 | `Ping` / `Pong`、`TestMsg`（历史保留） |
| `auth/auth.proto` | login → db、game → db | `RegisterReq/Resp`、`LoginReq/Resp`、`PlayerLoadReq/Resp` |
| `session/session.proto` | gateway/scene → db、login → db | `SessionVerifyReq/Resp`、`SessionActivateReq/Resp` |
| `route/route.proto` | login / game / gateway → db | `RouteRequest` / `RouteReply`（pick/get/set/del 共用） |
| `player/player_login.proto` | login → game | `PlayerLoginReq/Resp` |
| `player/player_offline.proto` | gateway → game / scene | `PlayerOfflineNotify` |
| `player/player_data.proto` | client → gateway → game | `PlayerDataGetReq/Resp`、`PlayerDataSetReq/Resp` |
| `game/game_client.proto` | client ⇄ gateway ⇄ game | `ClientMessage`、`EchoMessage` |
| `scene/scene.proto` | client ⇄ gateway ⇄ game、game → db、scene → db、client ⇄ scene | `EnterSceneReq/Resp`、`SliceResolveReq/Resp`、`ScenePresenceRequest/Reply`、`SceneClientMessage`、`SceneReply` |
| `sidecar/messaging.proto` | client → gateway → NATS → mail/chat | `MailSend/Resp`、`ChatMessage/Resp` |

消息编号/路由规则不在这里定义，见 `resource/config/message_ids.yml`（唯一事实来源）。

## 生成物

- C++：`cpp_services/protobuf/<domain>/<name>.pb.{h,cc}`，include 根是 `cpp_services/protobuf`，
  使用方写 `#include "auth/auth.pb.h"`（只引自己用到的域，不再有一个 `msg.pb.h` 总头）。
- Go：全部生成到 `go_services/protobuf/<name>.pb.go`，仍是单一 `msgpb` 包；
  文件名是 proto 的基名，**不同目录下的 proto 基名必须全局唯一**（如 `player_login.proto` 而不是 `login.proto`）。
- 每个 proto 文件都必须带 `option go_package = "gbserver/go_services/protobuf;msgpb";`。
- 重新生成：
  - Windows：`resource\proto\proto.bat`
  - Linux：`resource/proto/proto.sh`
  - 脚本会递归收集 `resource/proto/**/*.proto`；新增/删除 proto 后同步更新
    `cpp_services/protobuf/CMakeLists.txt` 的源文件列表；改消息后重跑 `proto_to_lua.py` 更新 Lua 绑定。
- 历史 `msg.proto` 已按域拆分；Lua 绑定生成物在 `cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp`
  （`proto_to_lua.py` 生成，含全部消息类型；改 proto 后执行 `python3 resource/proto/proto_to_lua.py`，
  Windows 可跑 `register_sol.bat`）。
