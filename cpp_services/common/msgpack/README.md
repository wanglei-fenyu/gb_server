# msgpack 封装（msgpack）

一句话：**对 msgpack 的薄封装**，用于 RPC 参数与消息的序列化/反序列化。
Lua 侧通过 `cpp_services/common/script/register_script.cpp` 暴露的 `msgpack` 绑定调用，NATS 消息也支持 msgpack 模式。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `msgpack.hpp` / `msgpack.cpp` | 打包/解包接口、多参数往返、错误处理（截断数据返回错误码而不是崩溃） |

## 相关使用位置

- `cpp_services/common/network/rpc/`：RPC 调用参数序列化；
- `cpp_services/common/script/register_script.cpp`：`msgpack` Lua 绑定；
- `cpp_services/common/middleware/nats/`：NATS 的 msgpack 发布/订阅模式；
- `tests/lua/unit/msgpack_test.lua`：Lua 侧整数（±2^53 边界）、浮点、字符串分段长度、
  表/嵌套表、20 参数、多次 unpack 覆盖。

## 相关测试与基准

| 文件 | 覆盖 |
|---|---|
| `tests/unit/msgpack/msgpack_test.cpp` | 标量/容器/多参数往返、截断数据返回错误码不崩溃、200 轮随机字节不崩溃 |
| `tests/microbench/route_hash_msgpack_bench.cpp` | msgpack pack/unpack map 与 4KB 字符串吞吐 |
| `tests/lua/integration/nats_test.lua` | NATS msgpack 模式 Pub/Sub |

测试体系见 [测试手册](../../../tests/README.md)。
