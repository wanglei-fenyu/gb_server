# Go protobuf 生成代码（go_services/protobuf）

一句话：**由 `resource/proto/<domain>/*.proto` 生成的 Go 代码**；无论源文件按域怎么分目录，
Go 侧始终是单一 `msgpb` 包、平铺在本目录。不要手动改生成文件。

## 目录里有什么

| 文件 | 内容 |
|---|---|
| `common.pb.go` | `Ping`/`Pong`、`TestMsg` |
| `auth.pb.go` | `RegisterReq/Resp`、`LoginReq/Resp`、`PlayerLoadReq/Resp` |
| `session.pb.go` | `SessionVerifyReq/Resp`、`SessionActivateReq/Resp` |
| `route.pb.go` | `RouteRequest` / `RouteReply` |
| `player_login.pb.go` / `player_offline.pb.go` / `player_data.pb.go` | 登录落点、下线通知、玩家业务数据 |
| `game_client.pb.go` | `ClientMessage` / `EchoMessage` |
| `scene.pb.go` | 场景入口/切片/在场/直连消息 |
| `messaging.pb.go` | `MailSend/Resp`、`ChatMessage/Resp` |

每个 proto 都声明 `option go_package = "gbserver/go_services/protobuf;msgpb";`，
生成目录由 `protoc-gen-go` 的 `paths=import` + `module=gbserver/go_services` 决定——
所以源码分目录而 Go 包不分目录，Go 代码里的 import 路径保持 `gbserver/go_services/protobuf` 不变。
文件名是 proto 的**基名**（`auth.proto` → `auth.pb.go`），因此不同域下的 proto 基名必须全局唯一。

## 怎么重新生成

改了 `resource/proto/` 下的 `.proto` 后：

```bash
cd resource/proto
./proto_go.sh      # Windows: proto_go.bat；只生成 Go
./proto.sh         # 同时生成 C++ 与 Go（推荐）
```

脚本统一用 `resource/proto/proto_go.sh|bat`：`protoc-gen-go` 缺失时会在
`go_services/` 下按需 `go build` 到 `tools/protoc-gen-go(.exe)`（不入库）。

新加 `.proto` 时**必须**写 `option go_package`，否则 protoc-gen-go 会拒绝生成；
同时把消息加入 `resource/config/message_ids.yml`（若它是新的消息类型）及 `internal/common/msgids` 常量。

## 需要注意

- Go 生成物不参与 C++ CMake 构建；C++ 生成物在 `cpp_services/protobuf/<domain>/`，
  由 `gb_proto` 编译（见 `cpp_services/protobuf/README.md`）。
- 协议里还有一层 **30 字节 `Meta`**（C++ `cpp_services/component/net/io/message_meta.h`；
  Go `internal/common/protocol`），那是框架自己的线协议头，和 protobuf 消息体是两回事。
  NATS 消息 = `Meta(30B) + protobuf/JSON body`，Go 侧用 `protocol.Wrap/Unwrap` 对齐。
- 单测 `internal/common/msgids` 会校验 `message_ids.yml` 里引用的每个 `proto` 名都存在于
  本目录的 `*.pb.go`（`type X struct`），proto 改名/删消息时需同步清单。
- `internal/common/protocol/proto_interop_test.go` 验证 `msgpb.TestMsg` 与 `Wrap/Unwrap` 配合后字段无损。

## 相关文档

- [proto 源目录与归属表](../../resource/proto/README.md)
- [C++ protobuf 生成代码](../../cpp_services/protobuf/README.md)、[工具目录](../../tools/README.md)
- [Go 服务架构](../README.md)、[Go 服务使用手册](../USAGE.md)
