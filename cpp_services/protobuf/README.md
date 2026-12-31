# Protobuf 生成代码（cpp_services/protobuf）

一句话：**由 `resource/proto/<domain>/*.proto` 生成的 C++ 代码**，按功能域镜像子目录，
与 Go 侧的 `go_services/protobuf/` 对应；不要手动改这个目录里的生成文件。

## 目录结构

源 proto 按功能域分目录（`resource/proto/README.md` 有完整归属表），生成物镜像同样布局：

```
cpp_services/protobuf/
  common/common.pb.{h,cc}       # Ping/Pong、TestMsg
  auth/auth.pb.{h,cc}           # 注册/登录/玩家基础资料加载
  session/session.pb.{h,cc}     # session_verify / session_activate
  route/route.pb.{h,cc}         # 路由 pick/get/set/del
  player/player_login.pb.{h,cc}
  player/player_offline.pb.{h,cc}
  player/player_data.pb.{h,cc}
  game/game_client.pb.{h,cc}
  scene/scene.pb.{h,cc}
  sidecar/messaging.pb.{h,cc}
```

- include 根是 `cpp_services/protobuf`（`gb_proto` PUBLIC 导出），使用方**只引自己用到的域**：
  `#include "auth/auth.pb.h"`、`#include "session/session.pb.h"`……
  旧的 `protobuf/msg.pb.h` 总头已随 `msg.proto` 拆分删除。
- 生成物内部按 `--proto_path=resource/proto` 的虚拟路径互相/自包含（如 `auth/auth.pb.h`），
  所以 `gb_proto` 同时导出 `cpp_services/protobuf`；`cpp_services` 旧根保留以兼容历史路径。

## 怎么重新生成

改了 `resource/proto/` 下的 `.proto` 后，用统一脚本（递归收集 `resource/proto/**/*.proto`）：

```bash
cd resource/proto
./proto.sh        # Windows: proto.bat；同时生成 C++ 与 Go
./proto_go.sh     # 只生成 Go
```

- C++：`protoc --proto_path=resource/proto --cpp_out=cpp_services/protobuf`
- Go：`protoc --go_out=go_services --go_opt=paths=import --go_opt=module=gbserver/go_services`，
  所有 proto 共用 `option go_package = "gbserver/go_services/protobuf;msgpb"`，仍生成到单一
  `go_services/protobuf/*.pb.go`（文件名取 proto 基名，必须全局唯一）。
- 新增/删除 proto 文件时同步更新 `cpp_services/protobuf/CMakeLists.txt` 的源文件列表。
- Lua 绑定生成器 `resource/proto/proto_to_lua.py` 递归收集全部 proto，产物在
  `cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp`（模块实现单元，
  按 `module gb.assembly.script;` 自动归属 `gb_assembly`；覆盖全部消息类型，改 proto 后需重新生成）。

## 需要注意

- **Windows 上 protobuf 用 DLL**：`PROTOBUF_USE_DLLS` 必须定义（各目标通过
  `add_definitions(-DPROTOBUF_USE_DLLS)` 处理）。
- Lua 侧通过 `cpp_services/protobuf/register_lua/assembly_script-proto_msg.cpp` 的 proto 绑定访问消息类型，
  `tests/lua/unit/proto_test.lua` 覆盖 `TestMsg.new()`、setter/getter、重复字段 `add_person`/`person_size`、
  `clear_*`、`create_msg` 等。
- 协议里还有一层 **30 字节 `Meta`**（`cpp_services/component/net/io/message_meta.h`，`#pragma pack(1)`），
  那是框架自己的线协议头，和 protobuf 消息体是两回事；跨语言（Go）通信对齐的是 `Meta`。
  详见 [网络模块](../component/net/README.md) 与 [Go 服务架构](../../go_services/README.md)。

## 相关文档

- [proto 源目录与归属表](../../resource/proto/README.md)
- [构建配置](../../cmake/README.md)、[工具目录](../../tools/README.md)、[Go protobuf 生成物](../../go_services/protobuf/README.md)
- [Lua 与热重载](../component/script/README.md)、[测试手册](../../tests/README.md)
