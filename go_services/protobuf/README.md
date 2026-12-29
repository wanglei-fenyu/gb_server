# Go protobuf 生成代码（go_services/protobuf）

一句话：**由 `resource/proto/*.proto` 生成的 Go 代码**，与 C++ 侧的 `cpp_services/protobuf/` 目录对应，
不要手动改这个目录里的文件。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `msg.pb.go` | protoc-gen-go 生成的 `msgpb` 包（如 `TestMsg`），供 Go 服务与 C++/Lua 侧按同一份契约通信 |

生成物包名由 `.proto` 中的 `option go_package = "gbserver/go_services/protobuf;msgpb";` 决定，
Go 侧 import 路径为 `gbserver/go_services/protobuf`（包名 `msgpb`）。

## 怎么重新生成

改了 `res/proto/` 下的 `.proto` 后，在项目根执行任一入口：

```bash
# 推荐：一次生成 C++（cpp_services/protobuf/）与 Go（go_services/protobuf/）
cd res/proto && ./proto.sh          # Windows: proto.bat

# 只生成 Go
cd res/proto && ./proto_go.sh       # Windows: proto_go.bat
```

脚本会用 `tools/protoc` + `protoc-gen-go` 生成。`protoc-gen-go` 由脚本在
`go_services/` 下按需执行 `go build` 编译到 `tools/protoc-gen-go(.exe)`，
**不入库**（`.gitignore` 忽略 `*.exe`，仅 `protoc.exe` 例外）；
依赖版本跟随 `go_services/go.mod` 的 `google.golang.org/protobuf`。

新加 `.proto` 时必须写 `option go_package`，否则 protoc-gen-go 会拒绝生成。

## 需要注意

- Go 生成物**不参与 C++ CMake 构建**：C++ 的 `cpp_services/protobuf/*.pb.{h,cc}` 由
  `collectAllSrcFiles` 编进每个可执行目标，Go 侧由 `go_services/go.mod` 管理，二者互不影响。
- 协议里还有一层 **30 字节 `Meta`**（C++ `cpp_services/common/network/io/message_meta.h`，`#pragma pack(1)`；
  Go `internal/common/protocol`），那是框架自己的线协议头，和 protobuf 消息体是两回事。
  NATS 消息 = `Meta(30B) + protobuf/JSON body`，Go 侧用 `protocol.Wrap/Unwrap` 对齐。
- 单测 `internal/common/protocol/proto_interop_test.go` 验证 `msgpb.TestMsg` 与
  `Wrap/Unwrap` 配合后字段无损，改契约后应同步更新该测试。

## 相关文档

- [C++ protobuf 生成代码](../../cpp_services/protobuf/README.md)、[工具目录](../../tools/README.md)
- [Go 服务架构](../README.md)、[Go 服务使用手册](../USAGE.md)
