# Protobuf 生成代码（cpp_services/protobuf）

一句话：**由 `resource/proto/*.proto` 生成的 C++ 代码**，与 Go 侧的 `go_services/protobuf/` 对应，
不要手动改这个目录里的文件。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `msg.pb.h` / `msg.pb.cc` | protoc 生成的消息类（如 `TestMsg`），供 C++ 与 Lua 绑定使用 |

代码里统一用 `#include "cpp_services/protobuf/msg.pb.h"`（仓库根在 include 路径中）。

## 怎么重新生成

改了 `resource/proto/` 下的 `.proto` 后，用 `tools/protoc`（Windows 为 `protoc.exe`）重新生成到本目录：

```bash
tools/protoc --cpp_out=cpp_services/protobuf -I resource/proto resource/proto/msg.proto
```

一次性生成 C++ 与 Go 两套产物用 `resource/proto/proto.sh`（Windows `proto.bat`），只生成 Go 用
`resource/proto/proto_go.sh`（Windows `proto_go.bat`），产物落在 `go_services/protobuf/`。

C++ 生成文件会被所有可执行目标通过 `collectAllSrcFiles` 一并编译，见 [构建配置](../../cmake/README.md)。

## 需要注意

- **Windows 上 protobuf 用 DLL**：`PROTOBUF_USE_DLLS` 必须定义（各目标通过
  `add_definitions(-DPROTOBUF_USE_DLLS)` 处理）。
- Lua 侧通过 `cpp_services/assembly/script/assembly_script.cpp` 的 proto 绑定访问消息类型，
  `tests/lua/unit/proto_test.lua` 覆盖 `TestMsg.new()`、setter/getter、重复字段 `add_person`/`person_size`、
  `clear_*`、`create_msg` 等。
- 协议里还有一层 **30 字节 `Meta`**（`cpp_services/component/net/io/message_meta.h`，`#pragma pack(1)`），
  那是框架自己的线协议头，和 protobuf 消息体是两回事；跨语言（Go）通信对齐的是 `Meta`。
  详见 [网络模块](../component/net/README.md) 与 [Go 服务架构](../../go_services/README.md)。

## 相关文档

- [构建配置](../../cmake/README.md)、[工具目录](../../tools/README.md)、[Go protobuf 生成物](../../go_services/protobuf/README.md)
- [Lua 与热重载](../component/script/README.md)、[测试手册](../../tests/README.md)
