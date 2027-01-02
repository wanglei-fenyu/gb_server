# msgpack 封装（msgpack）

一句话：**对 msgpack 的薄封装**，用于 RPC 参数与消息的序列化/反序列化。
Lua 侧通过 `cpp_services/assembly/script/assembly_script.cpp` 暴露的 `msgpack` 绑定调用，NATS 消息也支持 msgpack 模式。

## 目录里有什么

模块 `gb.base.msgpack` 独占本目录，文件扁平放置：主接口 `msgpack.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用（`export module <主模块> : <分片>;`，模块内 `import :<分片>;`），外部统一 `import <主模块>;`，不直接引用分片。

| 文件 | 分片 | 作用 |
|---|---|---|
| `msgpack.cppm`（主接口） | — | MessagePack 编解码（类型/特征/Packer/Unpacker） |
| `msgpack-packer.cppm` | `:packer` | Packer 打包器、pack 重载与特化 |
| `msgpack-traits.cppm` | `:traits` | 类型特征（is_containe/is_map/...）与 for_each |
| `msgpack-types.cppm` | `:types` | 错误码、错误类别、error_code 与 format_t |
| `msgpack-unpacker.cppm` | `:unpacker` | Unpacker 解包器与 unpack 重载 |
| `msgpack.cpp` | — | 实现单元（`module gb.base.msgpack;`） |

## 相关使用位置

- `cpp_services/runtime/rpc/`：RPC 调用参数序列化；
- `cpp_services/assembly/script/assembly_script.cpp`：`msgpack` Lua 绑定；
- `cpp_services/component/middleware/nats/`：NATS 的 msgpack 发布/订阅模式；
- `tests/lua/unit/msgpack_test.lua`：Lua 侧整数（±2^53 边界）、浮点、字符串分段长度、
  表/嵌套表、20 参数、多次 unpack 覆盖。

## 相关测试与基准

| 文件 | 覆盖 |
|---|---|
| `tests/unit/msgpack/msgpack_test.cpp` | 标量/容器/多参数往返、截断数据返回错误码不崩溃、200 轮随机字节不崩溃 |
| `tests/unit/msgpack/msgpack_lua_unpack_test.cpp` | Lua 栈解包：非法/截断容器报错并回滚栈、部分成功只统计已解出的值、嵌套与 16/32 位容器正常解码 |
| `tests/microbench/route_hash_msgpack_bench.cpp` | msgpack pack/unpack map 与 4KB 字符串吞吐 |
| `tests/lua/integration/nats_test.lua` | NATS msgpack 模式 Pub/Sub |

测试体系见 [测试手册](../../../tests/README.md)。
