# 链路追踪（trace）

一句话：`gb.base.trace`：trace_id 生成/归一化与 `ScopedTrace` 上下文，让一次请求跨线程、跨进程的日志都能用 `tid=` 串联。

## 目录里有什么

模块 `gb.base.trace` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.trace;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `trace.cppm`（主接口） | — | 由 gb_base 原头文件合并而来（S4 模块化） |
| `trace.cpp` | — | 实现单元（`module gb.base.trace;`） |
