# 轻量网络日志（log_net）

一句话：`gb.base.log.net`：网络层轻量日志接口 `netlog::info/warn/error`（不依赖 spdlog，供底层模块打日志）。

## 目录里有什么

模块 `gb.base.log.net` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.log.net;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `log_net.cppm`（主接口） | — | 由 gb_base 原头文件合并而来（S4 模块化） |
