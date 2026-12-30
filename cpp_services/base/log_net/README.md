# 轻量网络日志（log_net）

一句话：`gb.base.log.net`：网络层轻量日志接口 `netlog::info/warn/error`（不依赖 spdlog，供底层模块打日志）。

## 目录里有什么

模块 `gb.base.log.net` 独占本目录，文件扁平放置：主接口 `<模块名>.cppm`、分片 `<模块名>-<分片>.cppm`、实现单元 `<模块名>[-<分片>].cpp`。
分片只在本模块内使用，外部统一 `import gb.base.log.net;`。

| 文件 | 分片 | 作用 |
|---|---|---|
| `log_net.cppm`（主接口） | — | 由 gb_base 原头文件合并而来（S4 模块化） |

## 为什么单独一个目录（不并进 `base/log`）

`gb.base.log` 依赖 spdlog、格式化与 trace 上下文，而 `base/buffer`、`component/net` 这类底层模块只需要一个极轻的日志出口；
把 `gb.base.log.net` 单独成模块/目录，可以：
- 让底层模块只依赖 `gb.base.log.net`，不被迫拖入 spdlog 和完整日志实现（编译时间与依赖面都更小）；
- 保持「一个模块独占一个目录、一模块一主接口」的约定，不把两个模块混进 `base/log/`。
