# 缓冲区与压缩（buffer）

一句话：**网络收发用的分块缓冲区，以及 LZ4 / Gzip / Zlib 压缩流**。协议解析、消息序列化都靠它，
配合 `cpp_services/common/network/message_stream/` 做分片重组与粘包处理。

## 目录里有什么

| 文件 | 作用 |
|---|---|
| `buffer.h/.cpp`、`buffer_handle.h` | `WriteBuffer` / `ReadBuffer`：`Next` / `BackUp` / `Skip` / `ByteCount` 等 protobuf 风格分块接口 |
| `block_wrappers.cpp/.h`、`tran_buf_pool.h` | 块封装与传输缓冲池 |
| `compressed_def.h`、`compressed_stream.h/.cpp` | 压缩类型枚举与压缩流 |
| `lz4.h/.cpp`、`gzip_stream.h/.cpp` | LZ4、Gzip/Zlib 实现 |

## 怎么用

```cpp
WriteBuffer buf;
buf.SetData(...);            // 或 Reserve / Append(ReadBuffer*)
auto* p = buf.Next(n);       // 取可写块

ReadBuffer in(...);
auto block = in.Next();      // 取可读块
in.BackUp(n);                // 退回多余字节（ReadMeta 就靠这个）
```

`ReadMeta` 在 `cpp_services/common/network/io/message_meta.h` 里要求 `Next()` 返回的数据长度 ≥ `meta_size`，
`memcpy` 只拷贝 `meta_size` 字节（固定 30 字节的 `Meta`），多余字节用 `BackUp` 退回。详见 [网络模块](../network/README.md)。

## 压缩

`compressed_stream` 按 `compressed_def.h` 的枚举创建对应压缩/解压流，支持 LZ4、Gzip、Zlib；
未知类型返回空指针（不崩溃）。微基准里 LZ4 压缩 64KB 可压缩数据约 1.2 GB/s、Gzip 约 168 MB/s。

## 相关测试与基准

| 文件 | 覆盖 |
|---|---|
| `tests/unit/buffer/buffer_test.cpp` | 往返、空缓冲、跨多块扩展、Reserve/SetData、Next/BackUp/Skip/ByteCount、Append |
| `tests/unit/buffer/compression_test.cpp` | LZ4/Gzip/Zlib 小数据、空数据、单字节、1MB 多块可压缩/随机往返、未知类型 |
| `tests/unit/network/framing_test.cpp` | 真实 TCP 栈分片重组、粘包顺序 |
| `tests/microbench/buffer_bench.cpp` | 64B/4KB/1MB 写入、ToString/Next 吞吐、压缩解压 MB/s |
