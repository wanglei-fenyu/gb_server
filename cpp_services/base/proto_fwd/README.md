# protobuf 前向声明（proto_fwd）

一句话：`gb.base.proto_fwd`：统一持有 `google::protobuf::Message` 的前向声明，避免多个模块重复前置声明导致 MSVC/Clang 的符号归属冲突。

## 目录里有什么

模块 `gb.base.proto_fwd` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.proto_fwd;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `proto_fwd.cppm`（主接口） | — | google::protobuf::Message 前向声明模块 |
